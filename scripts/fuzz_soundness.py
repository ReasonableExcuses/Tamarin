#!/usr/bin/env python3
"""Grammar-based zero-unsafe soundness fuzzer for Tamarin.

Generates syntactically valid, zero-`unsafe`, zero-`extern "C"` Tamarin programs
combining references, `swap`, recursion, early returns, `defer`, owning structs
(`Vec<int>`, `Vec<Vec<int>>`), `h.v.init()`, `enum`/`match`, slices/`as_slice()`,
loops (`for`/`while`/`do-while`, `break`/`continue`), `if`/`else`, `switch`,
`parallel for` + `reduction`, arithmetic, indexing, and `move()`.

Any program accepted by `tamarin check --strict-ffi -I lib` is compiled and
executed at `-O0` and `-O3`. Flags compiler ICEs/crashes/hangs, runtime crashes,
and `-O0` vs `-O3` semantic divergence, saving repros to `--out-dir`.

With `--sanitize` (Linux/POSIX with Clang ASan+UBSan+LSan runtimes), also builds
and executes accepted programs under AddressSanitizer + UndefinedBehaviorSanitizer
+ LeakSanitizer.
"""

from __future__ import annotations

import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def is_crash_exit(code: int) -> bool:
    if code < 0:
        return True
    u = code & 0xFFFFFFFF
    return u >= 0xC0000000


def is_deterministic_trap(code: int, stderr: str) -> bool:
    if code == 0 or is_crash_exit(code):
        return False
    return "TAMARIN runtime error:" in stderr


class ProgramGenerator:
    """Seeded grammar generator producing diverse zero-unsafe Tamarin programs."""

    def __init__(self, rng: random.Random) -> None:
        self.rng = rng

    def gen_program(self, idx: int) -> str:
        r = self.rng
        use_vec = r.random() < 0.70
        use_nested_vec = use_vec and (r.random() < 0.45)
        use_enum = r.random() < 0.55
        use_holder = use_vec and (r.random() < 0.55)
        use_pfor = r.random() < 0.45
        use_rec = r.random() < 0.40
        use_defer = r.random() < 0.40
        use_swap = r.random() < 0.55
        use_slice = r.random() < 0.55
        use_ptr = r.random() < 0.50

        imports: list[str] = []
        if use_vec:
            imports.append("import std.collections.vec as vec;")
        parts: list[str] = []

        parts.append("struct Pair { int a; int b; };")
        if use_enum:
            parts.append("enum Outcome { Ok(int), Empty, Bad(int) }")
        if use_holder:
            parts.append("struct Holder { vec::Vec<int> v; int tag; };")

        if use_swap:
            parts.append(
                "void swap_int(int& a, int& b) {\n"
                "    int tmp = a;\n"
                "    a = b;\n"
                "    b = tmp;\n"
                "}"
            )
            parts.append(
                "void bump(int& x, int d) { x = x + d; }"
            )

        if use_rec:
            depth = r.randint(2, 6)
            parts.append(
                "int rec_sum(int n, int acc) {\n"
                "    if (n <= 0) { return acc; }\n"
                "    if ((n & 1) == 0) { return rec_sum(n - 1, acc + n); }\n"
                "    return rec_sum(n - 1, acc - n);\n"
                "}"
            )
            self._rec_depth = depth

        if use_vec and r.random() < 0.5:
            parts.append(
                "int[] leak_or_borrow(vec::Vec<int>& v) {\n"
                "    return v.as_slice();\n"
                "}"
            )

        if use_vec and r.random() < 0.35:
            # Deliberately adversarial helper: mutates Vec by ref.
            parts.append(
                "void grow_vec(vec::Vec<int>& v, int n) {\n"
                "    for (int i = 0; i < n; ++i) { v.push(i + 1); }\n"
                "}"
            )

        if use_enum:
            parts.append(
                "Outcome classify(int x) {\n"
                "    if (x == 0) { return Outcome::Empty; }\n"
                "    if (x < 0) { return Outcome::Bad(x); }\n"
                "    return Outcome::Ok(x * 2);\n"
                "}"
            )

        body: list[str] = []
        body.append(f"    int x = {r.randint(1, 20)};")
        body.append(f"    int y = {r.randint(1, 20)};")
        body.append("    int acc = 0;")
        arr_n = r.choice([4, 6, 8])
        vals = ", ".join(str(r.randint(-10, 30)) for _ in range(arr_n))
        body.append(f"    int arr[{arr_n}] = {{ {vals} }};")
        body.append(f"    Pair p = {{ {r.randint(1, 15)}, {r.randint(1, 15)} }};")

        if use_ptr:
            mode = r.choice(["nll_ok", "alias_mut", "loop_carried", "null_arith", "field_ptr", "addr_deref"])
            if mode == "nll_ok":
                body.append("    int* px = &x;")
                body.append("    int py = *px;")
                body.append("    x = x + 3;")
                body.append("    acc = acc + py + x;")
            elif mode == "alias_mut":
                body.append("    int* px = &x;")
                body.append("    int* qx = px;")
                if r.random() < 0.6:
                    body.append("    x = x + 5;")
                body.append("    acc = acc + *qx;")
            elif mode == "loop_carried":
                body.append("    int* lp = &x;")
                body.append("    for (int li = 0; li < 3; ++li) {")
                if r.random() < 0.5:
                    body.append("        x = x + 1;")
                body.append("        acc = acc + *lp;")
                body.append("    }")
            elif mode == "null_arith":
                body.append("    int* np = (int*)null;")
                if r.random() < 0.5:
                    body.append("    int* nq = np + 1;")
                    body.append("    acc = acc + *nq;")
                else:
                    body.append("    acc = acc + (np != null ? *np : 0);")
            elif mode == "field_ptr":
                body.append("    int* fp = &p.a;")
                body.append("    p.b = p.b + 2;")
                body.append("    acc = acc + *fp + p.b;")
            else:
                body.append("    int* ap = &x;")
                body.append("    int* aq = &(*ap);")
                if r.random() < 0.5:
                    body.append("    x = 77;")
                body.append("    acc = acc + *aq;")

        if use_swap:
            smode = r.choice(["distinct", "fields", "const_idx", "dyn_idx", "self_alias", "const_var_idx"])
            if smode == "distinct":
                body.append("    swap_int(x, y);")
            elif smode == "fields":
                body.append("    swap_int(p.a, p.b);")
            elif smode == "const_idx":
                body.append("    swap_int(arr[0], arr[1]);")
            elif smode == "dyn_idx":
                body.append(f"    int si = {r.randint(0, arr_n - 1)}; int sj = {r.randint(0, arr_n - 1)};")
                body.append("    swap_int(arr[si], arr[sj]);")
            elif smode == "self_alias":
                body.append("    swap_int(x, x);")
            else:
                body.append("    const int ci = 0;")
                body.append("    swap_int(arr[0], arr[ci]);")

        if use_defer:
            dmode = r.choice(["scalar", "ptr_read"])
            if dmode == "scalar":
                body.append("    defer { acc = acc + 0; };")
            else:
                body.append("    int dv = 5;")
                body.append("    int* dp = &dv;")
                body.append("    defer { int _d = *dp; };")
                if r.random() < 0.5:
                    body.append("    dv = 99;")

        if use_slice:
            slmode = r.choice(["ok", "overlap_pfor", "swap_overlap", "enum_escape"])
            if slmode == "ok":
                body.append(f"    int sl[] = arr[0..{arr_n}];")
                body.append("    for (int si = 0; si < (int)len(sl); ++si) { acc = acc + sl[si]; }")
            elif slmode == "overlap_pfor":
                body.append(f"    int sa[] = arr[0..{arr_n - 1}];")
                body.append(f"    int sb[] = arr[1..{arr_n}];")
                body.append(f"    parallel for (int pi = 0; pi < {arr_n - 1}; ++pi) {{ sa[pi] = sb[pi] + 1; }}")
            elif slmode == "swap_overlap" and use_swap:
                body.append(f"    int sa[] = arr[0..{arr_n - 1}];")
                body.append(f"    int sb[] = arr[1..{arr_n}];")
                body.append("    swap_int(sa[0], sb[0]);")
            else:
                body.append(f"    int sl[] = arr[0..{arr_n}];")
                body.append("    acc = acc + sl[0];")

        if use_vec:
            body.append("    vec::Vec<int> v;")
            body.append("    v.init();")
            n_push = r.randint(0, 10)
            for k in range(n_push):
                body.append(f"    v.push({r.randint(-5, 50)});")
            vmode = r.choice(["basic", "as_slice_grow", "as_slice_mut", "empty_release", "closure_cap"])
            if vmode == "basic":
                body.append("    if (v.size() > 0) { acc = acc + v.get(0); }")
            elif vmode == "as_slice_grow":
                body.append("    int vs[] = v.as_slice();")
                if r.random() < 0.5:
                    body.append("    v.push(999);")
                body.append("    if (len(vs) > 0) { acc = acc + vs[0]; }")
            elif vmode == "as_slice_mut":
                body.append("    int vs[] = v.as_slice();")
                if r.random() < 0.6:
                    body.append("    v.release();")
                body.append("    if (len(vs) > 0) { acc = acc + vs[0]; }")
            elif vmode == "empty_release":
                body.append("    v.clear();")
                body.append("    v.release();")
                body.append("    v.push(13);")
                body.append("    acc = acc + v.get(0);")
            else:
                body.append("    int vs[] = v.as_slice();")
                body.append("    auto clf = () => (len(vs) > 0 ? vs[0] : 0);")
                if r.random() < 0.5:
                    body.append("    for (int ci = 0; ci < 16; ++ci) { v.push(ci); }")
                body.append("    acc = acc + clf();")

        if use_holder:
            hmode = r.choice(["ok", "cond_init", "double_init", "after_move"])
            body.append("    Holder h;")
            if hmode == "ok":
                body.append("    h.v.init();")
                body.append("    h.v.push(7);")
                body.append("    acc = acc + h.v.get(0);")
            elif hmode == "cond_init":
                body.append("    if (x > 10) { h.v.init(); }")
                body.append("    h.v.push(7);")
                body.append("    acc = acc + h.v.get(0);")
            elif hmode == "double_init":
                body.append("    h.v.init();")
                body.append("    if (x > 0) { h.v.init(); }")
                body.append("    acc = acc + h.v.size();")
            else:
                body.append("    h.v.init();")
                body.append("    vec::Vec<int> taken = move(h.v);")
                body.append("    h.v.init();")
                body.append("    acc = acc + taken.size() + h.v.size();")

        if use_nested_vec:
            nvmode = r.choice(["push_pop", "cond_move", "overwrite", "clear_reuse", "self_set"])
            body.append("    vec::Vec<vec::Vec<int>> grid;")
            body.append("    grid.init();")
            body.append("    for (int gi = 0; gi < 6; ++gi) {")
            body.append("        vec::Vec<int> row;")
            body.append("        row.init();")
            body.append("        row.push(gi + 1);")
            if nvmode == "cond_move":
                body.append("        if ((gi & 1) == 0) { grid.push(move(row)); }")
            else:
                body.append("        grid.push(move(row));")
            body.append("    }")
            if nvmode == "push_pop":
                body.append("    if (grid.size() > 0) { vec::Vec<int> pr = grid.pop(); acc = acc + pr.get(0); }")
            elif nvmode == "overwrite":
                body.append("    if (grid.size() > 0) { vec::Vec<int> nr; nr.init(); nr.push(88); grid.set(0, move(nr)); acc = acc + grid.get_ref(0).get(0); }")
            elif nvmode == "clear_reuse":
                body.append("    grid.clear();")
                body.append("    vec::Vec<int> rr; rr.init(); rr.push(5); grid.push(move(rr));")
                body.append("    acc = acc + grid.get_ref(0).get(0);")
            elif nvmode == "self_set":
                body.append("    if (grid.size() > 0) { grid.set(0, move(grid.get_ref(0))); acc = acc + grid.get_ref(0).get(0); }")

        # Control flow mix: switch + do-while + break/continue
        body.append("    int li = 0;")
        body.append("    do {")
        body.append("        switch (li % 3) {")
        body.append("            case 0: acc = acc + x; break;")
        body.append("            case 1: li = li + 1; continue;")
        body.append("            default: acc = acc - y; break;")
        body.append("        }")
        body.append("        li = li + 1;")
        body.append(f"    }} while (li < {r.randint(2, 5)});")

        if use_enum:
            body.append("    Outcome oc = classify(x - y);")
            body.append("    match (oc) {")
            body.append("        Outcome::Ok(v) => { acc = acc + v; }")
            body.append("        Outcome::Empty => { acc = acc + 1; }")
            body.append("        Outcome::Bad(e) => { acc = acc - e; }")
            body.append("    }")

        if use_rec:
            body.append(f"    acc = acc + rec_sum({self._rec_depth}, 0);")

        if use_pfor:
            pfmode = r.choice(["reduction_ok", "helper_race", "helper_global", "helper_slice_race", "disjoint_chunk", "array_diag"])
            if pfmode == "reduction_ok":
                body.append("    int rsum = 0;")
                body.append("    parallel (reduction(+:rsum)) for (int pi = 0; pi < 16; ++pi) { rsum = rsum + pi; }")
                body.append("    acc = acc + rsum;")
            elif pfmode == "helper_race" and use_swap:
                body.append("    int shared = 0;")
                body.append("    parallel for (int pi = 0; pi < 16; ++pi) { bump(shared, 1); }")
                body.append("    acc = acc + shared;")
            elif pfmode == "helper_global":
                parts.insert(0, "int g_fuzz_cnt = 0;\nvoid fuzz_bump_g() { g_fuzz_cnt = g_fuzz_cnt + 1; }")
                body.append("    parallel for (int pi = 0; pi < 16; ++pi) { fuzz_bump_g(); }")
                body.append("    acc = acc + g_fuzz_cnt;")
            elif pfmode == "helper_slice_race":
                parts.insert(0, "void fuzz_wr0(int s[], int v) { s[0] = v; }")
                body.append("    int sdata[16];")
                body.append("    parallel for (int pi = 0; pi < 16; ++pi) { fuzz_wr0(sdata, pi); }")
                body.append("    acc = acc + sdata[0];")
            elif pfmode == "disjoint_chunk":
                parts.insert(0, "void fuzz_fill_chunk(int c[], int v) { for (int k = 0; k < (int)len(c); ++k) { c[k] = v + k; } }")
                body.append("    int cdata[64];")
                body.append("    parallel for (int pi = 0; pi < 16; ++pi) {")
                body.append("        int ch[] = cdata[(pi * 4)..((pi + 1) * 4)];")
                body.append("        fuzz_fill_chunk(ch, pi);")
                body.append("    }")
                body.append("    acc = acc + cdata[7];")
            else:
                body.append("    int pdata[16];")
                body.append("    for (int pi = 0; pi < 16; ++pi) { pdata[pi] = pi; }")
                body.append("    parallel for (int pi = 0; pi < 16; ++pi) { pdata[pi] = pdata[pi] * 2; }")
                body.append("    acc = acc + pdata[3];")

        # Targeted v1.3.0 probes: interprocedural disjoint slices, conditional stored borrows, JsonDocument::parse_owned, Channel<T>
        v130_mode = r.choice(["none", "none", "bounce_alias", "bounce_disjoint", "cond_store", "json_owned", "chan_int", "chan_vec"])
        if v130_mode == "bounce_alias" and use_swap:
            parts.append("void fz_bounce(int a[], int b[]) { swap_int(a[0], b[0]); }")
            body.append("    int bdata[8] = {1,2,3,4,5,6,7,8};")
            body.append("    int ba[] = bdata[0..4]; int bb[] = bdata[2..6];")
            body.append("    fz_bounce(ba, bb); acc = acc + bdata[0];")
        elif v130_mode == "bounce_disjoint" and use_swap:
            parts.append("void fz_bounce_ok(int a[], int b[]) { swap_int(a[0], b[0]); }")
            body.append("    int bd1[4] = {1,2,3,4}; int bd2[4] = {5,6,7,8};")
            body.append("    fz_bounce_ok(bd1, bd2); acc = acc + bd1[0] + bd2[0];")
        elif v130_mode == "cond_store":
            parts.append("struct FzDoc { const char src[]; void pick(bool f, const char a[], const char b[]) { if (f) { this.src = a; } else { this.src = b; } } char first() const { return this.src[0]; } };")
            body.append("    char fa[4] = {65,66,67,68}; char fb[4] = {69,70,71,72};")
            body.append("    FzDoc fd; fd.pick(x > 0, fa, fb);")
            if r.random() < 0.5:
                body.append("    fa[0] = 33;")
            body.append("    acc = acc + (int)fd.first();")
        elif v130_mode == "json_owned":
            imports.append("import std.json as fz_json;")
            imports.append("import std.string as fz_str;")
            parts.append('fz_json::JsonDocument fz_mk_owned() { fz_str::String s; s.init_from("{\\"v\\":7}"); fz_json::JsonDocument d; d.init(); d.parse_owned(move(s)); return move(d); }')
            body.append('    fz_json::JsonDocument fjd = fz_mk_owned();')
            body.append('    int fjn = fjd.find_field(fjd.root(), "v"); if (fjn >= 0) { acc = acc + fjd.as_int(fjn); } fjd.release();')
        elif v130_mode == "chan_int":
            imports.append("import std.sync as fz_sync;")
            body.append("    fz_sync::Channel<int> fch; fch.init(4); fch.try_send(x); int fco = 0; if (fch.try_recv(fco)) { acc = acc + fco; } fch.close(); fch.release();")
        elif v130_mode == "chan_vec":
            imports.append("import std.sync as fz_sync;")
            if "import std.collections.vec as vec;" not in imports:
                imports.append("import std.collections.vec as vec;")
            body.append("    fz_sync::Channel<vec::Vec<int>> fvch; fvch.init(4); vec::Vec<int> fvr; fvr.init(); fvr.push(9); fvch.try_send(move(fvr)); vec::Vec<int> fvo; fvo.init(); if (fvch.try_recv(fvo)) { acc = acc + fvo.get(0); } fvo.release(); fvch.close(); fvch.release();")

        # Arithmetic stress (avoid trivial constant folding)
        amode = r.choice(["normal", "shift_w", "ovf", "div_dyn", "nan_cast"])
        if amode == "shift_w":
            body.append("    int sh = (x > 0) ? 32 : 1;")
            body.append("    acc = acc + (1 << sh);")
        elif amode == "ovf":
            body.append("    int big = 2147483647;")
            body.append("    acc = acc + (big + x);")
        elif amode == "div_dyn":
            body.append("    int denom = (x > 100) ? 0 : 3;")
            body.append("    acc = acc + (y / denom);")
        elif amode == "nan_cast":
            body.append("    double fz = (x > 0) ? 0.0 : 1.0;")
            body.append("    double fnan = fz / fz;")
            body.append("    int fi = (int)fnan;")
            body.append("    acc = acc + (fi == 0 ? 0 : 1);")
        else:
            body.append("    acc = (acc * 3 + x - y) % 97;")

        # Null-pointer / nullable-field probe
        if r.random() < 0.15:
            body.append("    Pair* pnull = null;")
            body.append("    if (x > 1000) { acc = acc + pnull->b; }")
        body.append("    int outCode = acc & 63;")
        body.append("    return outCode;")

        parts.append("int main() {\n" + "\n".join(body) + "\n}")
        header = [f"// fuzz_soundness case #{idx}"] + imports
        return "\n\n".join(header + parts) + "\n"


def run_cmd(cmd: list[str], timeout: float = 15.0, env: dict[str, str] | None = None) -> tuple[int, str, str]:
    try:
        p = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout, errors="replace", env=env)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -999, "", "TIMEOUT"
    except Exception as e:
        return -998, "", str(e)


def find_tamarin() -> Path:
    for cand in (
        ROOT / "build" / "Release" / "tamarin.exe",
        ROOT / "build" / "tamarin",
        ROOT / "build-asan" / "tamarin",
    ):
        if cand.exists():
            return cand
    return Path("tamarin")


def main() -> int:
    ap = argparse.ArgumentParser(description="Grammar-based zero-unsafe soundness fuzzer for Tamarin")
    ap.add_argument("--count", type=int, default=600, help="Number of programs to generate (default: 600)")
    ap.add_argument("--seed", type=int, default=20261225, help="Deterministic PRNG seed")
    ap.add_argument("--tamarin", type=Path, default=None, help="Path to tamarin binary")
    ap.add_argument("--out-dir", type=Path, default=None, help="Directory to save repros (default: temp dir)")
    ap.add_argument("--sanitize", action="store_true", help="Compile & run accepted programs under ASan+UBSan+LSan (Linux/Clang)")
    ap.add_argument("--tsan", action="store_true", help="Compile & run concurrent accepted programs under TSan (Linux/Clang)")
    args = ap.parse_args()

    tam = args.tamarin or find_tamarin()
    lib = ROOT / "lib"
    rng = random.Random(args.seed)
    gen = ProgramGenerator(rng)

    out_dir = args.out_dir or Path(tempfile.mkdtemp(prefix="tamarin_soundness_fuzz_"))
    out_dir.mkdir(parents=True, exist_ok=True)
    repro_dir = out_dir / "repros"
    repro_dir.mkdir(exist_ok=True)

    stats = {
        "generated": 0,
        "checker_rejected": 0,
        "checker_accepted": 0,
        "checker_ice_or_hang": 0,
        "build_failed_after_accept": 0,
        "compiled_both": 0,
        "run_ok": 0,
        "run_deterministic_trap": 0,
        "run_crash_or_hang": 0,
        "o0_o3_diverge": 0,
        "sanitizer_run": 0,
        "sanitizer_hits": 0,
        "tsan_run": 0,
        "tsan_hits": 0,
    }
    ext = ".exe" if os.name == "nt" else ""
    t0 = time.perf_counter()

    clang_exe = shutil.which("clang++") or shutil.which("clang")
    rt_lib = None
    for cand in (
        ROOT / "build-asan" / "libtamarin_runtime.a",
        ROOT / "build" / "libtamarin_runtime.a",
    ):
        if cand.exists():
            rt_lib = cand
            break
    tsan_rt_lib = ROOT / "build-tsan" / "libtamarin_runtime.a"
    if not tsan_rt_lib.exists():
        tsan_rt_lib = None

    with tempfile.TemporaryDirectory(prefix="tam_fuzz_work_") as work_s:
        work = Path(work_s)
        for i in range(args.count):
            stats["generated"] += 1
            src = gen.gen_program(i)
            tmn = work / f"fuzz_{i:04d}.tmn"
            tmn.write_text(src, encoding="utf-8")

            chk_ec, chk_out, chk_err = run_cmd([str(tam), "check", "--strict-ffi", "-I", str(lib), str(tmn)], timeout=15)
            if is_crash_exit(chk_ec) or chk_ec == -999:
                stats["checker_ice_or_hang"] += 1
                (repro_dir / f"ice_{i:04d}.tmn").write_text(src, encoding="utf-8")
                continue
            if chk_ec != 0:
                stats["checker_rejected"] += 1
                continue
            stats["checker_accepted"] += 1

            exe0 = work / f"fuzz_{i:04d}_O0{ext}"
            exe3 = work / f"fuzz_{i:04d}_O3{ext}"
            b0_ec, b0_out, b0_err = run_cmd([str(tam), "build", "-O0", "--strict-ffi", "-I", str(lib), str(tmn), "-o", str(exe0)], timeout=25)
            b3_ec, b3_out, b3_err = run_cmd([str(tam), "build", "-O3", "--strict-ffi", "-I", str(lib), str(tmn), "-o", str(exe3)], timeout=25)
            if b0_ec != 0 or b3_ec != 0 or not exe0.exists() or not exe3.exists():
                stats["build_failed_after_accept"] += 1
                (repro_dir / f"buildfail_{i:04d}.tmn").write_text(
                    f"// b0={b0_ec} b3={b3_ec}\n// err0={(b0_err or b0_out)[:240]!r}\n// err3={(b3_err or b3_out)[:240]!r}\n" + src,
                    encoding="utf-8",
                )
                continue
            stats["compiled_both"] += 1

            r0_ec, r0_out, r0_err = run_cmd([str(exe0)], timeout=5)
            r3_ec, r3_out, r3_err = run_cmd([str(exe3)], timeout=5)

            if is_crash_exit(r0_ec) or is_crash_exit(r3_ec) or r0_ec == -999 or r3_ec == -999:
                stats["run_crash_or_hang"] += 1
                (repro_dir / f"crash_{i:04d}.tmn").write_text(
                    f"// r0={r0_ec} ({hex(r0_ec & 0xFFFFFFFF)}) r3={r3_ec} ({hex(r3_ec & 0xFFFFFFFF)})\n"
                    f"// err0={r0_err.strip()!r} err3={r3_err.strip()!r}\n" + src,
                    encoding="utf-8",
                )
            elif r0_ec != r3_ec or r0_out != r3_out:
                stats["o0_o3_diverge"] += 1
                (repro_dir / f"diverge_{i:04d}.tmn").write_text(
                    f"// O0 exit={r0_ec} out={r0_out!r} err={r0_err.strip()!r}\n"
                    f"// O3 exit={r3_ec} out={r3_out!r} err={r3_err.strip()!r}\n" + src,
                    encoding="utf-8",
                )
            elif is_deterministic_trap(r0_ec, r0_err):
                stats["run_deterministic_trap"] += 1
            else:
                stats["run_ok"] += 1

            if args.sanitize and clang_exe and rt_lib and os.name != "nt":
                ll = work / f"fuzz_{i:04d}.ll"
                obj = work / f"fuzz_{i:04d}.o"
                sbin = work / f"fuzz_{i:04d}_asan"
                em_ec, em_out, _ = run_cmd([str(tam), "build", "-O0", "--emit-llvm", "--emit=obj", "--strict-ffi", "-I", str(lib), str(tmn), "-o", str(obj)], timeout=20)
                if em_ec == 0:
                    ll_lines = []
                    for ln in em_out.splitlines():
                        if ln.startswith("TAMARIN: Successfully "):
                            break
                        ll_lines.append(ln)
                    ll.write_text("\n".join(ll_lines) + "\n", encoding="utf-8")
                    cc_ec, _, _ = run_cmd([clang_exe, "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-O1", "-g", str(ll), str(rt_lib), "-lm", "-lpthread", "-ldl", "-o", str(sbin)], timeout=30)
                    if cc_ec == 0 and sbin.exists():
                        stats["sanitizer_run"] += 1
                        senv = os.environ.copy()
                        senv["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1:abort_on_error=1"
                        senv["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"
                        se_ec, _, se_err = run_cmd([str(sbin)], timeout=5, env=senv)
                        is_tam_trap = is_deterministic_trap(se_ec, se_err)
                        has_ubsan_err = (
                            "SUMMARY: UndefinedBehaviorSanitizer" in se_err
                            or any(
                                "runtime error:" in ln.replace("TAMARIN runtime error:", "")
                                for ln in se_err.splitlines()
                            )
                        )
                        has_san_marker = (
                            "AddressSanitizer:" in se_err
                            or "LeakSanitizer:" in se_err
                            or "ThreadSanitizer:" in se_err
                        )
                        if (
                            has_san_marker
                            or has_ubsan_err
                            or (not is_tam_trap and is_crash_exit(se_ec))
                        ):
                            stats["sanitizer_hits"] += 1
                            (repro_dir / f"asan_{i:04d}.tmn").write_text(
                                f"// asan_exit={se_ec}\n// {se_err[:400]!r}\n" + src,
                                encoding="utf-8",
                            )

            if args.tsan and clang_exe and tsan_rt_lib and os.name != "nt" and ("parallel " in src or "Channel<" in src):
                ll = work / f"fuzz_{i:04d}_tsan.ll"
                obj = work / f"fuzz_{i:04d}_tsan.o"
                tbin = work / f"fuzz_{i:04d}_tsan"
                em_ec, em_out, _ = run_cmd([str(tam), "build", "-O0", "--emit-llvm", "--emit=obj", "--strict-ffi", "-I", str(lib), str(tmn), "-o", str(obj)], timeout=20)
                if em_ec == 0:
                    ll_lines = []
                    for ln in em_out.splitlines():
                        if ln.startswith("TAMARIN: Successfully "):
                            break
                        ll_lines.append(ln)
                    ll.write_text("\n".join(ll_lines) + "\n", encoding="utf-8")
                    cc_ec, _, _ = run_cmd([clang_exe, "-fsanitize=thread", "-fno-omit-frame-pointer", "-O1", "-g", str(ll), str(tsan_rt_lib), "-lm", "-lpthread", "-ldl", "-o", str(tbin)], timeout=30)
                    if cc_ec == 0 and tbin.exists():
                        stats["tsan_run"] += 1
                        tenv = os.environ.copy()
                        tenv["TSAN_OPTIONS"] = "halt_on_error=1:second_deadlock_stack=1"
                        te_ec, _, te_err = run_cmd([str(tbin)], timeout=5, env=tenv)
                        if "ThreadSanitizer:" in te_err or (not is_deterministic_trap(te_ec, te_err) and is_crash_exit(te_ec)):
                            stats["tsan_hits"] += 1
                            (repro_dir / f"tsan_{i:04d}.tmn").write_text(
                                f"// tsan_exit={te_ec}\n// {te_err[:400]!r}\n" + src,
                                encoding="utf-8",
                            )

    dt = time.perf_counter() - t0
    print(f"=== Tamarin Soundness Fuzz Report ({dt:.1f}s, seed={args.seed}) ===")
    for k, v in stats.items():
        print(f"  {k:28s}: {v}")
    print(f"  repros saved in             : {repro_dir}")
    bad = (
        stats["checker_ice_or_hang"]
        + stats["build_failed_after_accept"]
        + stats["run_crash_or_hang"]
        + stats["o0_o3_diverge"]
        + stats["sanitizer_hits"]
        + stats["tsan_hits"]
    )
    return 1 if bad > 0 else 0


if __name__ == "__main__":
    raise SystemExit(main())
