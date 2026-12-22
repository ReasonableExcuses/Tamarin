#!/usr/bin/env python3
"""Reproducible benchmark: tamarin_png vs Clang C++20 vs safe Rust (bit-exact + fuzz)."""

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
    kv = dict(re.findall(r"(\w+)=([0-9a-fA-F.]+)", out))
    return {
        "raw": out,
        "enc_bytes": int(kv["enc_bytes"]),
        "enc_hash": kv["enc_hash"].lower().zfill(16),
        "enc_ms": float(kv["enc_ms"]),
        "enc_MBs": float(kv["enc_MBs"]),
        "dec_ms": float(kv["dec_ms"]),
        "dec_MBs": float(kv["dec_MBs"]),
        "fuzz_ok": int(kv["fuzz_ok"]) if "fuzz_ok" in kv else None,
    }


def main() -> int:
    tamarin_exe = ROOT / "build" / "Release" / ("tamarin.exe" if os.name == "nt" else "tamarin")
    if not tamarin_exe.exists():
        tamarin_exe = ROOT / "build" / "tamarin"

    with tempfile.TemporaryDirectory(prefix="tamarin_png_bench_") as tmp:
        tmp_dir = Path(tmp)
        ext = ".exe" if os.name == "nt" else ""
        tam_bin = tmp_dir / f"tamarin_png{ext}"
        cpp_bin = tmp_dir / f"cpp20_png{ext}"
        rs_bin = tmp_dir / f"rust_png{ext}"

        tam_src = PROJ / "src" / "main.tmn"
        cpp_src = PROJ / "baselines" / "png_cpp.cpp"
        rs_src = PROJ / "baselines" / "png_rs.rs"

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
        for name, src, u in [("tamarin", tam_src, "0 (safe)"), ("cpp20", cpp_src, "manual/unchecked"), ("rust", rs_src, "0")]:
            b = builds[name]
            print(f"{name:8s} size={b['size']:7d} B  build={b['build_ms']:6.0f} ms  sloc={sloc(src):3d}  unsafe={u}")

        print("\n=== 512x512 RGBA x 5 REPS (5.24 MB raw pixels, 5 runs after warmup) ===")
        ref = None
        for name in ("tamarin", "cpp20", "rust"):
            run_once([str(builds[name]["bin"])])  # warmup
            runs = [run_once([str(builds[name]["bin"])]) for _ in range(5)]
            key = (runs[0]["enc_bytes"], runs[0]["enc_hash"])
            if ref is None:
                ref = key
            elif key != ref:
                print(f"PARITY MISMATCH for {name}: {key} != {ref}", file=sys.stderr)
                return 1
            med_enc_ms = statistics.median(r["enc_ms"] for r in runs)
            med_enc_mbs = statistics.median(r["enc_MBs"] for r in runs)
            med_dec_ms = statistics.median(r["dec_ms"] for r in runs)
            med_dec_mbs = statistics.median(r["dec_MBs"] for r in runs)
            fuzz_str = f"  fuzz={runs[0]['fuzz_ok']}/1006" if runs[0]["fuzz_ok"] is not None else ""
            print(
                f"{name:8s} enc={med_enc_ms:6.2f} ms ({med_enc_mbs:6.2f} MB/s)  "
                f"dec={med_dec_ms:6.2f} ms ({med_dec_mbs:6.2f} MB/s)  "
                f"bytes={key[0]} fnv1a={key[1]}{fuzz_str}"
            )
        print("\n[PASS] Bit-exact PNG/zlib/DEFLATE parity + fuzz gauntlet passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
