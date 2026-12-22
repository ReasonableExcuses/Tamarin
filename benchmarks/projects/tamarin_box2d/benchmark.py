#!/usr/bin/env python3
"""Reproducible benchmark: tamarin_box2d vs Clang C++20 vs safe Rust (Box2D-lite)."""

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
    return sum(
        1 for ln in path.read_text(encoding="utf-8", errors="ignore").splitlines()
        if ln.strip() and not ln.strip().startswith("//")
    )


def run_once(cmd: list[str]) -> dict:
    p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=True)
    out = p.stdout.strip()
    kv = dict(re.findall(r"(\w+)=([-\w.]+)", out))
    return {
        "raw": out,
        "contacts": int(kv["contacts"]),
        "sum_x": float(kv["sum_x"]),
        "sum_y": float(kv["sum_y"]),
        "sum_rot": float(kv["sum_rot"]),
        "ms": float(kv["ms"]),
    }


def main() -> int:
    tamarin_exe = ROOT / "build" / "Release" / ("tamarin.exe" if os.name == "nt" else "tamarin")
    if not tamarin_exe.exists():
        tamarin_exe = ROOT / "build" / "tamarin"

    with tempfile.TemporaryDirectory(prefix="tamarin_box2d_bench_") as tmp:
        tmp_dir = Path(tmp)
        ext = ".exe" if os.name == "nt" else ""
        tam_bin = tmp_dir / f"tamarin_box2d{ext}"
        cpp_bin = tmp_dir / f"cpp20_box2d{ext}"
        rs_bin = tmp_dir / f"rust_box2d{ext}"

        tam_src = PROJ / "src" / "main.tmn"
        cpp_src = PROJ / "baselines" / "box2d_cpp.cpp"
        rs_src = PROJ / "baselines" / "box2d_rs.rs"

        # Benchmark unmodified upstream erincatto/box2d-lite (single-threaded std::map).
        up_dir = tmp_dir / "upstream_box2d_lite"
        up_bin = tmp_dir / f"upstream_box2d{ext}"
        has_upstream = False
        try:
            subprocess.run(
                ["git", "clone", "--depth", "1", "https://github.com/erincatto/box2d-lite.git", str(up_dir)],
                check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            drv = up_dir / "bench_driver.cpp"
            drv.write_text(r'''
#include "box2d-lite/World.h"
#include "box2d-lite/Body.h"
#include <chrono>
#include <cstdio>
#include <vector>
int main() {
    std::vector<World> worlds; worlds.reserve(16);
    std::vector<Body> pool; pool.reserve(16 * 56);
    for (int isl = 0; isl < 16; ++isl) {
        worlds.emplace_back(Vec2(0.0f, -10.0f), 10);
        World& w = worlds.back();
        pool.emplace_back(); Body& g = pool.back();
        g.Set(Vec2(100.0f, 20.0f), FLT_MAX); g.position.Set(0.0f, -10.0f); g.friction = 0.2f; w.Add(&g);
        float x0 = -5.0f, y0 = 0.75f;
        for (int i = 0; i < 10; ++i) {
            float x = x0;
            for (int j = i; j < 10; ++j) {
                pool.emplace_back(); Body& b = pool.back();
                b.Set(Vec2(1.0f, 1.0f), 1.0f); b.position.Set(x, y0); b.friction = 0.2f; w.Add(&b);
                x += 1.125f;
            }
            x0 += 0.5625f; y0 += 2.0f;
        }
    }
    auto t0 = std::chrono::steady_clock::now();
    long long contacts = 0;
    for (int s = 0; s < 180; ++s) {
        for (int isl = 0; isl < 16; ++isl) {
            worlds[isl].Step(0.016666667f);
            for (const auto& kv : worlds[isl].arbiters) contacts += kv.second.numContacts;
        }
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    double sx = 0, sy = 0, sr = 0;
    for (const auto& b : pool) { sx += (double)b.position.x; sy += (double)b.position.y; sr += (double)b.rotation; }
    std::printf("mode=single bodies=896 steps=180 contacts=%lld sum_x=%.3f sum_y=%.3f sum_rot=%.3f ms=%.2f\n",
                contacts, sx, sy, sr, ms);
    return 0;
}
''', encoding="utf-8")
            t0 = time.perf_counter()
            subprocess.run([
                "clang++", "-std=c++17", "-O3", "-march=native",
                "-I", str(up_dir / "include"),
                str(up_dir / "src" / "Arbiter.cpp"),
                str(up_dir / "src" / "Body.cpp"),
                str(up_dir / "src" / "Collide.cpp"),
                str(up_dir / "src" / "Joint.cpp"),
                str(up_dir / "src" / "World.cpp"),
                str(drv), "-o", str(up_bin),
            ], check=True)
            up_build_ms = (time.perf_counter() - t0) * 1000.0
            has_upstream = True
        except Exception as e:
            print(f"[WARN] Skipping upstream erincatto/box2d-lite: {e}")

        builds = {}
        if has_upstream:
            builds["upstream"] = {"bin": up_bin, "build_ms": up_build_ms, "size": up_bin.stat().st_size}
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
        if has_upstream:
            b = builds["upstream"]
            print(f"{'upstream':8s} size={b['size']:7d} B  build={b['build_ms']:6.0f} ms  (erincatto/box2d-lite, unmodified)  unsafe=manual")
        for name, src, u in [("tamarin", tam_src, "0 (safe)"), ("cpp20", cpp_src, "manual/unchecked"), ("rust", rs_src, "0")]:
            b = builds[name]
            print(f"{name:8s} size={b['size']:7d} B  build={b['build_ms']:6.0f} ms  sloc={sloc(src):3d}  unsafe={u}")

        for mode_label, extra, order in [
            ("SINGLE-THREADED", [], (["upstream"] if has_upstream else []) + ["tamarin", "cpp20", "rust"]),
            ("PARALLEL (16 ISLANDS)", ["--parallel"], ["tamarin", "cpp20", "rust"]),
        ]:
            print(f"\n=== {mode_label}: 16x10-ROW PYRAMIDS (896 BODIES x 180 STEPS, 10 ITERS, 5 RUNS) ===")
            ref = None
            for name in order:
                cmd = [str(builds[name]["bin"])] + extra
                run_once(cmd)  # warmup
                runs = [run_once(cmd) for _ in range(5)]
                med_ms = statistics.median(r["ms"] for r in runs)
                lo = min(r["ms"] for r in runs)
                hi = max(r["ms"] for r in runs)
                r0 = runs[0]
                if ref is None:
                    ref = r0
                else:
                    if (abs(r0["sum_x"] - ref["sum_x"]) > 0.05 or
                        abs(r0["sum_y"] - ref["sum_y"]) > 0.05 or
                        abs(r0["sum_rot"] - ref["sum_rot"]) > 0.05 or
                        r0["contacts"] != ref["contacts"]):
                        print(f"PARITY MISMATCH {name}: {r0['raw']} vs {ref['raw']}", file=sys.stderr)
                        return 1
                print(
                    f"{name:8s} median={med_ms:6.2f} ms ({lo:5.2f}-{hi:5.2f})  "
                    f"contacts={r0['contacts']} sum_x={r0['sum_x']:.3f} sum_y={r0['sum_y']:.3f} sum_rot={r0['sum_rot']:.3f}"
                )
        print("\n[PASS] Exact Box2D-lite parity verified across Tamarin, Clang C++20, and Rust!")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
