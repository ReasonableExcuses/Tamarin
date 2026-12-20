# tamarinjq

A `jq`-lite JSON query and aggregation benchmark written in Tamarin with **zero `unsafe` blocks**, showcasing `std.json` (tape AST), `std.string`, `std.time`, and `std.io`.

## What It Measures

- Constructs a 500-record JSON payload (`28,272` bytes) in memory.
- Parses and queries the payload **200 times** (`5.65 MB` total JSON input) using dotted path traversal (`meta.service.version`, `items`).
- Aggregates `score` for active records and counts `ap-south` records.
- Verifies deterministic parity across Tamarin and Python (`active=50000`, `ap_south=25000`, `checksum=24503800`).

## Measured Results (Windows AMD64, 3 Runs)

| Implementation | Compiler / Runtime | Binary Size | Compile Time | Median Elapsed | Median Throughput | Checksum |
| --- | --- | --- | --- | --- | --- | --- |
| `tamarinjq` (`src/main.tmn`) | `tamarin build -O3 -I lib` | `69,120` bytes (67.5 KB) | `971 ms` | `11.26 ms` (11.03–12.38 ms) | **478.84 MB/s** (435.41–488.80 MB/s) | `24503800` |
| `bench_py.py` (`json.loads`) | Python `3.13.5` | — | — | `46.36 ms` (43.63–46.45 ms) | `116.31 MB/s` (116.10–123.59 MB/s) | `24503800` |

Median speedup: **4.12x** vs CPython `json.loads` with identical output (`bytes=28272`, `active=50000`, `ap_south=25000`, `checksum=24503800`).

## Build & Run

```powershell
# Build with Tamarin
.\build\Release\tamarin.exe build -O3 -I lib benchmarks\projects\tamarinjq\src\main.tmn -o tamarinjq.exe
.\tamarinjq.exe

# Run Python baseline
python benchmarks\projects\tamarinjq\bench_py.py
```
