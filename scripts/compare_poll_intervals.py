#!/usr/bin/env python3
"""Compare HTTP completion polling intervals under a fixed local workload."""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import re
import socket
import subprocess
import time
from pathlib import Path
from typing import Any


ROOT = Path(__file__).resolve().parent.parent


def positive_int_list(value: str) -> list[int]:
    try:
        values = [int(part) for part in value.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected comma-separated positive integers") from error
    if not values or any(item <= 0 for item in values):
        raise argparse.ArgumentTypeError("expected comma-separated positive integers")
    return values


def percentile(values: list[float], fraction: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * fraction) - 1)]


def read_process_cpu_seconds(pid: int) -> float | None:
    try:
        raw = Path(f"/proc/{pid}/stat").read_text(encoding="ascii")
        # comm is parenthesized and may itself contain spaces.
        fields = raw[raw.rfind(")") + 2 :].split()
        # The suffix starts at proc field 3 (state); utime/stime are fields 14/15.
        ticks = int(fields[11]) + int(fields[12])
        return ticks / os.sysconf("SC_CLK_TCK")
    except (OSError, ValueError, IndexError):
        return None


def read_csv_metrics(path: Path, warmup_count: int) -> dict[str, Any]:
    with path.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream))
    measured = [row for row in rows if row.get("warmup", "false").lower() != "true"]
    successes = [row for row in measured if row.get("success", "false").lower() == "true"]
    dispatched = sum(row.get("dispatched", "true").lower() == "true" for row in measured)
    latencies = [
        float(row["completion_ms"]) - float(row["scheduled_arrival_ms"])
        for row in successes
    ]

    def total_ns(column: str) -> int:
        return sum(int(row[column]) for row in measured if row.get(column, ""))

    return {
        "scheduled_arrivals": len(measured),
        "dispatched": dispatched,
        "successes": len(successes),
        "failures": dispatched - len(successes),
        "undispatched": sum(row.get("dispatched", "true").lower() != "true" for row in measured),
        "dispatch_lag_ms_p95": percentile(
            [float(row["dispatch_lag_ms"]) for row in measured if row.get("dispatch_lag_ms")], 0.95
        ),
        "polling_requests": sum(int(row.get("polling_request_count") or 0) for row in measured),
        "tcp_connections": sum(int(row.get("tcp_connection_count") or 0) for row in measured),
        "scheduled_to_completion_latency_ms": {
            "p50": percentile(latencies, 0.50),
            "p95": percentile(latencies, 0.95),
            "p99": percentile(latencies, 0.99),
        },
        "server_stage_totals_ms": {
            "queue_wait": total_ns("server_queue_wait_ns") / 1_000_000,
            "batch_wait": total_ns("server_batch_wait_ns") / 1_000_000,
            "dispatch_wait": total_ns("server_dispatch_wait_ns") / 1_000_000,
            "execution": total_ns("server_execution_ns") / 1_000_000,
        },
        "warmup_rows": min(warmup_count, len(rows)),
    }


def reserve_local_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        return int(listener.getsockname()[1])


def wait_for_server(port: int, process: subprocess.Popen[str], timeout: float = 5.0) -> None:
    deadline = time.monotonic() + timeout
    request = b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"server exited early with status {process.returncode}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2) as client:
                client.sendall(request)
                if b"200 OK" in client.recv(1024):
                    return
        except OSError:
            time.sleep(0.05)
    raise TimeoutError(f"server did not become healthy on port {port}")


def run_once(args: argparse.Namespace, interval_ms: int, repetition: int) -> dict[str, Any]:
    run_name = f"poll-{interval_ms}ms-run-{repetition}"
    run_dir = args.output_dir / run_name
    run_dir.mkdir(parents=True, exist_ok=True)
    csv_path = run_dir / "requests.csv"
    port = reserve_local_port()
    server_log = (run_dir / "server.log").open("w", encoding="utf-8")
    server = subprocess.Popen(
        [
            str(args.server), str(port), "--backend", "synthetic",
            "--worker-count", str(args.server_workers),
            "--max-batch-size", str(args.max_batch_size),
            "--max-batch-delay-ms", str(args.max_batch_delay_ms),
        ],
        cwd=ROOT,
        stdout=server_log,
        stderr=subprocess.STDOUT,
        text=True,
    )
    try:
        wait_for_server(port, server)
        cpu_before = read_process_cpu_seconds(server.pid)
        started = time.monotonic()
        completed = subprocess.run(
            [
                str(args.load_generator), "fixed-rate", str(args.requests), str(args.rate),
                "--concurrency", str(args.concurrency), "--warmup-count", str(args.warmup),
                "--poll-interval-ms", str(interval_ms), "--http", "127.0.0.1", str(port),
                "--csv", str(csv_path),
            ],
            cwd=ROOT,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        elapsed = time.monotonic() - started
        cpu_after = read_process_cpu_seconds(server.pid)
        (run_dir / "load-generator.stdout.txt").write_text(completed.stdout, encoding="utf-8")
        (run_dir / "load-generator.stderr.txt").write_text(completed.stderr, encoding="utf-8")
        if completed.returncode != 0 or not csv_path.is_file():
            raise RuntimeError(f"load generator failed for {run_name} (exit {completed.returncode})")
        server_cpu = cpu_after - cpu_before if cpu_before is not None and cpu_after is not None else None
        client_cpu_match = re.search(r"client CPU: .*total=([0-9.]+)% of one core", completed.stdout)
        client_cpu_percent = float(client_cpu_match.group(1)) if client_cpu_match else None
        result = {
            "name": run_name,
            "poll_interval_ms": interval_ms,
            "repetition": repetition,
            "target_rate_per_second": args.rate,
            "requests_including_warmup": args.requests,
            "warmup_requests": args.warmup,
            "load_generator_concurrency": args.concurrency,
            "server_worker_count": args.server_workers,
            "max_batch_size": args.max_batch_size,
            "max_batch_delay_ms": args.max_batch_delay_ms,
            "wall_duration_seconds": elapsed,
            "server_cpu_seconds": server_cpu,
            "server_cpu_percent_of_one_core": (
                (100.0 * server_cpu / elapsed) if server_cpu is not None and elapsed > 0 else None
            ),
            "client_cpu_percent_of_one_core": client_cpu_percent,
            "load_generator_exit_code": completed.returncode,
            "csv": str(csv_path.relative_to(args.output_dir)),
            "metrics": read_csv_metrics(csv_path, args.warmup),
        }
        (run_dir / "result.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        return result
    finally:
        server.terminate()
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
        server_log.close()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=ROOT / "build/release/inferserve")
    parser.add_argument("--load-generator", type=Path, default=ROOT / "build/release/inferserve_load_generator")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "experiment-results/phase-c-poll-interval")
    parser.add_argument("--intervals-ms", type=positive_int_list, default=positive_int_list("1,5,10,25,50"))
    parser.add_argument("--requests", type=int, default=320)
    parser.add_argument("--warmup", type=int, default=20)
    parser.add_argument("--rate", type=int, default=100)
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--concurrency", type=int, default=16)
    parser.add_argument("--server-workers", type=int, default=1)
    parser.add_argument("--max-batch-size", type=int, default=8)
    parser.add_argument("--max-batch-delay-ms", type=int, default=25)
    args = parser.parse_args()
    args.server = args.server.resolve()
    args.load_generator = args.load_generator.resolve()
    args.output_dir = args.output_dir.resolve()
    if not args.server.is_file() or not args.load_generator.is_file():
        parser.error("server and load-generator executables must exist")
    if args.requests <= 1 or not 0 <= args.warmup < args.requests:
        parser.error("requests must exceed one and warmup must be in [0, requests)")
    if args.rate <= 0 or args.repetitions <= 0 or args.concurrency <= 0:
        parser.error("rate, repetitions, and concurrency must be positive")
    args.output_dir.mkdir(parents=True, exist_ok=True)

    results = [
        run_once(args, interval_ms, repetition)
        for repetition in range(1, args.repetitions + 1)
        for interval_ms in args.intervals_ms
    ]
    comparison = []
    for interval_ms in args.intervals_ms:
        group = [run for run in results if run["poll_interval_ms"] == interval_ms]

        def median(values: list[float]) -> float | None:
            return percentile(values, 0.5)

        comparison.append(
            {
                "poll_interval_ms": interval_ms,
                "repetitions": len(group),
                "median_scheduled_to_completion_latency_ms": {
                    key: median(
                        [
                            run["metrics"]["scheduled_to_completion_latency_ms"][key]
                            for run in group
                            if run["metrics"]["scheduled_to_completion_latency_ms"][key] is not None
                        ]
                    )
                    for key in ("p50", "p95", "p99")
                },
                "median_server_cpu_percent_of_one_core": median(
                    [
                        run["server_cpu_percent_of_one_core"]
                        for run in group
                        if run["server_cpu_percent_of_one_core"] is not None
                    ]
                ),
                "median_client_cpu_percent_of_one_core": median(
                    [
                        run["client_cpu_percent_of_one_core"]
                        for run in group
                        if run["client_cpu_percent_of_one_core"] is not None
                    ]
                ),
                "median_polling_requests_per_dispatched_request": median(
                    [
                        run["metrics"]["polling_requests"] / run["metrics"]["dispatched"]
                        for run in group
                        if run["metrics"]["dispatched"]
                    ]
                ),
                "median_tcp_connections_per_dispatched_request": median(
                    [
                        run["metrics"]["tcp_connections"] / run["metrics"]["dispatched"]
                        for run in group
                        if run["metrics"]["dispatched"]
                    ]
                ),
                "total_failures": sum(run["metrics"]["failures"] for run in group),
                "total_undispatched": sum(run["metrics"]["undispatched"] for run in group),
                "median_dispatch_lag_ms_p95": median(
                    [
                        run["metrics"]["dispatch_lag_ms_p95"]
                        for run in group
                        if run["metrics"]["dispatch_lag_ms_p95"] is not None
                    ]
                ),
            }
        )
    summary = {"configuration": vars(args), "comparison": comparison, "runs": results}
    summary["configuration"] = {
        key: str(value) if isinstance(value, Path) else value
        for key, value in summary["configuration"].items()
    }
    summary_path = args.output_dir / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(summary_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
