#!/usr/bin/env python3
"""Python baseline for tamarinjq benchmark (same payload, queries, checksum)."""
import json
import time


def build_payload(num_records: int) -> str:
    regions = ["us-east", "eu-west", "ap-south", "us-west"]
    items = [
        {
            "id": i,
            "score": (i * 37 + 13) % 1000,
            "active": (i & 1) == 0,
            "region": regions[i & 3],
        }
        for i in range(num_records)
    ]
    return json.dumps(
        {"meta": {"service": {"name": "tamarin-ingest", "version": 19}}, "items": items},
        separators=(",", ":"),
    )


def main() -> None:
    num_records = 500
    iters = 200
    payload = build_payload(num_records)
    payload_bytes = len(payload.encode("utf-8"))

    t0 = time.perf_counter_ns()
    checksum = 0
    active_total = 0
    ap_south_total = 0

    for _ in range(iters):
        doc = json.loads(payload)
        checksum += doc["meta"]["service"]["version"]
        for item in doc["items"]:
            if item["active"]:
                checksum += item["score"]
                active_total += 1
            if item["region"] == "ap-south":
                ap_south_total += 1

    t1 = time.perf_counter_ns()
    elapsed_ms = (t1 - t0) / 1_000_000.0
    mb_per_s = (payload_bytes * iters / (1024.0 * 1024.0)) / (elapsed_ms / 1000.0)
    print(
        f"python-json: records={num_records} iters={iters} bytes={payload_bytes} "
        f"active={active_total} ap_south={ap_south_total} checksum={checksum} "
        f"elapsed_ms={elapsed_ms:.3f} throughput_MBs={mb_per_s:.2f}"
    )


if __name__ == "__main__":
    main()
