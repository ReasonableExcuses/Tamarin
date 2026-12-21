import socket
import time


def handle_cmd(store: dict[int, int], req: bytes) -> bytes:
    if req.startswith(b"P"):
        return b"+PONG\n"
    if req.startswith(b"S"):
        parts = req.split()
        store[int(parts[1])] = int(parts[2])
        return b"+OK\n"
    if req.startswith(b"G"):
        k = int(req.split()[1])
        return f"{store.get(k, -1)}\n".encode("ascii")
    return b""


def main() -> None:
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", 0))
    listener.listen(16)
    port = listener.getsockname()[1]

    client = socket.create_connection(("127.0.0.1", port))
    server, _ = listener.accept()

    store: dict[int, int] = {}
    rounds = 5000
    t0 = time.perf_counter_ns()
    checksum = 0

    for i in range(rounds):
        key = i & 511
        val = (i * 37 + 13) % 10000

        client.sendall(f"SET {key} {val}\n".encode("ascii"))
        req = server.recv(64)
        server.sendall(handle_cmd(store, req))
        if len(client.recv(64)) != 4:
            raise RuntimeError("SET response mismatch")

        client.sendall(f"GET {key}\n".encode("ascii"))
        req = server.recv(64)
        server.sendall(handle_cmd(store, req))
        checksum += int(client.recv(64).strip())

        client.sendall(b"PING\n")
        req = server.recv(64)
        server.sendall(handle_cmd(store, req))
        if len(client.recv(64)) != 6:
            raise RuntimeError("PING response mismatch")
        checksum += 1

    t1 = time.perf_counter_ns()
    elapsed_ms = (t1 - t0) / 1e6
    total_ops = rounds * 3
    ops_per_sec = total_ops / (elapsed_ms / 1000.0)
    avg_us = (elapsed_ms * 1000.0) / total_ops
    print(
        f"python_kv: ops={total_ops} checksum={checksum} "
        f"elapsed_ms={elapsed_ms:.4f} ops_per_sec={ops_per_sec:.2f} avg_us={avg_us:.3f}"
    )

    server.close()
    client.close()
    listener.close()


if __name__ == "__main__":
    main()
