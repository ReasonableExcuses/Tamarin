# tamarin_kv

A zero-`unsafe` Redis-lite TCP key-value loopback benchmark written in Tamarin, showcasing `std.net` (Winsock2 / POSIX sockets), `std.collections.hash_map` (Swiss Table `HashMap<int, int>`), `std.time`, and `std.io`.

## What It Measures

- Opens a real IPv4 TCP loopback connection (`127.0.0.1` ephemeral port `0`).
- Runs **5,000 rounds** of `SET <k> <v>\n`, `GET <k>\n`, and `PING\n` (**15,000 TCP round-trip commands** total).
- Parses the line protocol, stores/retrieves values in `HashMap<int, int>` (512-key working set), and validates exact checksum parity (`24657500`).

## Measured Results (Windows AMD64, 3 Runs)

| Implementation | Binary Size | Compile Time | Median Elapsed | Median Throughput | Median Latency | Checksum |
| --- | --- | --- | --- | --- | --- | --- |
| `tamarin_kv` (`-O3 -I lib`) | `245,760` bytes (240.0 KB) | `2,161 ms` | **225.27 ms** (221.38–255.86 ms) | **66,588 ops/s** (58,625–67,757) | **15.02 µs/op** | `24657500` |
| `bench_py.py` (Python `3.13.5` `socket` + `dict`) | — | — | `252.20 ms` (246.76–252.69 ms) | `59,476 ops/s` (59,362–60,789) | `16.81 µs/op` | `24657500` |

Median speedup: **1.12×** over CPython with identical checksum (`24657500`). Runtime is dominated by Windows OS TCP loopback `send`/`recv` syscall round-trip latency (~15 µs/op).

## Build & Run

```powershell
.\build\Release\tamarin.exe build -O3 -I lib benchmarks\projects\tamarin_kv\src\main.tmn -o tamarin_kv.exe
.\tamarin_kv.exe

python benchmarks\projects\tamarin_kv\bench_py.py
```
