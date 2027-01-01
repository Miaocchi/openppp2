#!/usr/bin/env python3
"""Linux TCP loopback diagnostic; not PPP throughput or a pure kernel benchmark.

The Python receiver uses recv_into without per-read polling. Voluntary context
switches include runtime scheduling and are only a proxy for sleeps, not wakeups.
SO_RCVBUF is the buffer limit, sampled before transfer and after each MiB.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import platform
import resource
import socket
from statistics import median
import time


MIB = 1024 * 1024
BLOCK = bytes(MIB)
READ_KIB = (4, 16, 64)


def send_blocks(tx, mib):
    start = time.monotonic_ns()
    try:
        for _ in range(mib):
            if time.monotonic_ns() - start > 10_000_000_000:
                raise TimeoutError("transfer exceeded 10 seconds")
            tx.sendall(BLOCK)
    finally:
        tx.shutdown(socket.SHUT_WR)  # also wake a blocked reader on failure
    return start


def measure(pool, kib, mib):
    with socket.socket() as listener, socket.socket() as tx:
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        listener.settimeout(5)
        tx.settimeout(5)
        tx.connect(listener.getsockname())
        rx, peer = listener.accept()
        with rx:
            if peer != tx.getsockname():
                raise RuntimeError("unexpected loopback peer")
            buffer = bytearray(kib * 1024)
            received = calls = 0
            limits = [rx.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF)]
            before = resource.getrusage(resource.RUSAGE_THREAD).ru_nvcsw
            sender = pool.submit(send_blocks, tx, mib)
            while received < mib * MIB:
                n = rx.recv_into(buffer)
                if not n:
                    break
                received += n
                calls += 1
                if received >= len(limits) * MIB:
                    limits.append(rx.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF))
            end = time.monotonic_ns()
            switches = resource.getrusage(resource.RUSAGE_THREAD).ru_nvcsw - before
            elapsed = end - sender.result()
            if received != mib * MIB or rx.recv(1):
                raise RuntimeError("incorrect byte count or missing EOF")
            return {
                "received_bytes": received, "elapsed_ns": elapsed,
                "goodput_gbps": received * 8 / elapsed, "recv_calls": calls,
                "rcvbuf_bytes_per_mib": limits, "rx_voluntary_switches": switches,
            }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mib", type=int, default=32, help="MiB per transfer (1..512)")
    parser.add_argument("--repeats", type=int, default=3, help="rounds (1..20)")
    args = parser.parse_args()
    if platform.system() != "Linux" or not 1 <= args.mib <= 512 or not 1 <= args.repeats <= 20:
        parser.error("requires Linux, --mib 1..512, --repeats 1..20")

    samples = {k: [] for k in READ_KIB}
    with ThreadPoolExecutor(max_workers=1) as pool:
        pool.submit(time.monotonic_ns).result()  # exclude worker startup from switch counts
        for i in range(args.repeats):
            offset = i % len(READ_KIB)  # rotate to reduce order effects
            for k in READ_KIB[offset:] + READ_KIB[:offset]:
                samples[k].append(measure(pool, k, args.mib))
    print(json.dumps({
        "benchmark": "tcp_loopback_read_granularity", "kernel": platform.release(),
        "python": platform.python_version(), "write_bytes": MIB, "mib": args.mib,
        "repeats": args.repeats, "scope": __doc__,
        "results": [
            {"read_kib": k, "median_goodput_gbps": median(r["goodput_gbps"] for r in raw),
             "samples": raw} for k, raw in samples.items()
        ],
    }))


if __name__ == "__main__":
    main()
