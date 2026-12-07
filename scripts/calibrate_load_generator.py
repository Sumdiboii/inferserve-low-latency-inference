#!/usr/bin/env python3
"""Measure the HTTP load generator against a minimal local completion endpoint."""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import os
import platform
import resource
import statistics
import subprocess
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any


REPOSITORY_ROOT = Path(__file__).resolve().parent.parent


class EndpointState:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.next_request_id = 1
        self.inference_submissions = 0
        self.completion_polls = 0
        self.unexpected_requests = 0
        self.response_write_failures = 0

    def submit(self) -> int:
        with self.lock:
            request_id = self.next_request_id
            self.next_request_id += 1
            self.inference_submissions += 1
            return request_id

    def poll(self) -> None:
        with self.lock:
            self.completion_polls += 1

    def unexpected(self) -> None:
        with self.lock:
            self.unexpected_requests += 1

    def response_write_failed(self) -> None:
        with self.lock:
            self.response_write_failures += 1

    def snapshot(self) -> dict[str, int]:
        with self.lock:
            return {
                "inference_submissions": self.inference_submissions,
                "completion_polls": self.completion_polls,
                "unexpected_requests": self.unexpected_requests,
                "response_write_failures": self.response_write_failures,
            }


def make_handler(state: EndpointState) -> type[BaseHTTPRequestHandler]:
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def respond(self, status: int, body: dict[str, Any]) -> None:
            payload = json.dumps(body, separators=(",", ":")).encode("utf-8")
            try:
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(payload)
            except OSError:
                state.response_write_failed()
            self.close_connection = True

        def do_POST(self) -> None:
            if self.path != "/infer":
                state.unexpected()
                self.respond(404, {"error": "unknown endpoint"})
                return
            try:
                body_size = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                body_size = -1
            if body_size < 0 or body_size > 1024 * 1024:
                state.unexpected()
                self.respond(400, {"error": "invalid content length"})
                return
            self.rfile.read(body_size)
            request_id = state.submit()
            self.respond(202, {"request_id": request_id})

        def do_GET(self) -> None:
            prefix = "/results/"
            if not self.path.startswith(prefix) or not self.path[len(prefix):].isdigit():
                state.unexpected()
                self.respond(404, {"state": "unknown"})
                return
            state.poll()
            self.respond(200, {"state": "terminal", "status": "success"})

        def log_message(self, _format: str, *_args: object) -> None:
            return

    return Handler


class CalibrationHTTPServer(ThreadingHTTPServer):
    # The default socketserver backlog is five, which turns brief client bursts
    # into endpoint connect timeouts before the endpoint worker threads run.
    request_queue_size = 1024


def parse_rates(value: str) -> list[int]:
    try:
        rates = [int(part) for part in value.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("rates must be comma-separated positive integers") from error
    if not rates or any(rate <= 0 for rate in rates):
        raise argparse.ArgumentTypeError("rates must be comma-separated positive integers")
    return rates


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_csv_metrics(path: Path, warmup_count: int) -> dict[str, Any]:
    with path.open(newline="", encoding="utf-8") as source:
        rows = list(csv.DictReader(source))
    measured = [row for row in rows if row.get("warmup", "false").lower() != "true"]
    dispatched = [row for row in measured if row.get("dispatched", "true").lower() == "true"]
    successes = [row for row in dispatched if row.get("success", "false").lower() == "true"]
    failures = [row for row in dispatched if row.get("success", "false").lower() != "true"]
    undispatched = [row for row in measured if row.get("dispatched", "true").lower() != "true"]
    lag_values = [float(row["dispatch_lag_ms"]) for row in measured if row.get("dispatch_lag_ms")]
    latency_values = [
        float(row["completion_ms"]) - float(row["scheduled_arrival_ms"])
        for row in successes
    ]
    scheduled = [float(row["scheduled_arrival_ms"]) for row in measured]
    scheduled_window = (max(scheduled) - min(scheduled)) / 1000.0 if len(scheduled) > 1 else 0.0
    return {
        "total_rows": len(rows),
        "warmup_rows": min(warmup_count, len(rows)),
        "measured_scheduled_arrivals": len(measured),
        "measured_dispatched_callbacks": len(dispatched),
        "measured_successes": len(successes),
        "measured_failures": len(failures),
        "measured_undispatched": len(undispatched),
        "scheduled_arrival_window_seconds": scheduled_window,
        "successful_goodput_per_scheduled_window_second": (
            len(successes) / scheduled_window if scheduled_window > 0 else None
        ),
        "dispatch_lag_ms_p50": statistics.median(lag_values) if lag_values else None,
        "dispatch_lag_ms_p95": percentile(lag_values, 0.95),
        "dispatch_lag_ms_max": max(lag_values) if lag_values else None,
        "completion_latency_ms_p50": statistics.median(latency_values) if latency_values else None,
        "completion_latency_ms_p95": percentile(latency_values, 0.95),
        "completion_latency_ms_p99": percentile(latency_values, 0.99),
    }


def percentile(values: list[float], fraction: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    rank = max(1, int((len(ordered) * fraction) + 0.999999))
    return ordered[rank - 1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--load-generator",
        type=Path,
        default=REPOSITORY_ROOT / "build/release/inferserve_load_generator",
    )
    parser.add_argument(
        "--output-dir",
        type=Path,
        default=REPOSITORY_ROOT / "experiment-results/phase-c-load-generator-baseline",
    )
    parser.add_argument("--rates", type=parse_rates, default=parse_rates("250,500,1000,2000,4000"))
    parser.add_argument("--requests", type=int, default=2100, help="total requests per repetition")
    parser.add_argument("--warmup", type=int, default=100)
    parser.add_argument("--repetitions", type=int, default=3)
    parser.add_argument("--concurrency", type=int, default=32)
    args = parser.parse_args()

    binary = args.load_generator.resolve()
    if not binary.is_file():
        parser.error(f"load-generator executable does not exist: {binary}")
    if args.requests <= 1 or args.warmup < 0 or args.warmup >= args.requests:
        parser.error("requests must exceed one and warmup must be in [0, requests)")
    if args.repetitions <= 0 or not 1 <= args.concurrency <= 64:
        parser.error("repetitions must be positive and concurrency must be between 1 and 64")

    output_dir = args.output_dir.resolve()
    output_dir.mkdir(parents=True, exist_ok=True)
    state = EndpointState()
    endpoint = CalibrationHTTPServer(("127.0.0.1", 0), make_handler(state))
    endpoint.daemon_threads = True
    endpoint_thread = threading.Thread(target=endpoint.serve_forever, daemon=True)
    endpoint_thread.start()

    try:
        results: list[dict[str, Any]] = []
        for rate in args.rates:
            for repetition in range(1, args.repetitions + 1):
                run_name = f"rate-{rate}-run-{repetition}"
                csv_path = output_dir / run_name / "requests.csv"
                csv_path.parent.mkdir(parents=True, exist_ok=True)
                before_endpoint = state.snapshot()
                endpoint_cpu_before = time.process_time()
                usage_before = resource.getrusage(resource.RUSAGE_CHILDREN)
                started = time.perf_counter()
                command = [
                    str(binary), "fixed-rate", str(args.requests), str(rate),
                    "--concurrency", str(args.concurrency),
                    "--warmup-count", str(args.warmup),
                    "--http", "127.0.0.1", str(endpoint.server_port),
                    "--csv", str(csv_path),
                ]
                completed = subprocess.run(
                    command,
                    cwd=REPOSITORY_ROOT,
                    text=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    check=False,
                )
                elapsed = time.perf_counter() - started
                usage_after = resource.getrusage(resource.RUSAGE_CHILDREN)
                endpoint_cpu_seconds = time.process_time() - endpoint_cpu_before
                endpoint_after = state.snapshot()
                csv_metrics = read_csv_metrics(csv_path, args.warmup) if csv_path.exists() else {}
                endpoint_submissions = (
                    endpoint_after["inference_submissions"] - before_endpoint["inference_submissions"]
                )
                endpoint_polls = endpoint_after["completion_polls"] - before_endpoint["completion_polls"]
                result = {
                    "name": run_name,
                    "target_rate_per_second": rate,
                    "concurrency": args.concurrency,
                    "exit_code": completed.returncode,
                    "wall_duration_seconds": elapsed,
                    "load_generator_cpu_user_seconds": usage_after.ru_utime - usage_before.ru_utime,
                    "load_generator_cpu_system_seconds": usage_after.ru_stime - usage_before.ru_stime,
                    "load_generator_cpu_percent_of_one_core": (
                        100.0 * ((usage_after.ru_utime - usage_before.ru_utime) +
                                 (usage_after.ru_stime - usage_before.ru_stime)) / elapsed
                    ) if elapsed > 0 else None,
                    "endpoint_inference_submissions": endpoint_submissions,
                    "endpoint_completion_polls": endpoint_polls,
                    "endpoint_harness_process_cpu_seconds": endpoint_cpu_seconds,
                    "endpoint_harness_process_cpu_percent_of_one_core": (
                        100.0 * endpoint_cpu_seconds / elapsed if elapsed > 0 else None
                    ),
                    "endpoint_received_expected_requests": (
                        endpoint_submissions == args.requests and endpoint_polls == args.requests
                    ),
                    "endpoint_unexpected_requests": (
                        endpoint_after["unexpected_requests"] - before_endpoint["unexpected_requests"]
                    ),
                    "endpoint_response_write_failures": (
                        endpoint_after["response_write_failures"] - before_endpoint["response_write_failures"]
                    ),
                    "csv": str(csv_path.relative_to(output_dir)),
                    "csv_metrics": csv_metrics,
                }
                (csv_path.parent / "stdout.txt").write_text(completed.stdout, encoding="utf-8")
                (csv_path.parent / "stderr.txt").write_text(completed.stderr, encoding="utf-8")
                results.append(result)
                print(json.dumps(result, sort_keys=True), flush=True)

        summary = {
            "description": "HTTP load-generator calibration against an immediate-success local endpoint",
            "load_generator": str(binary),
            "load_generator_sha256": sha256_file(binary),
            "load_generator_source_revision": subprocess.run(
                ["git", "rev-parse", "HEAD"], cwd=REPOSITORY_ROOT,
                text=True, capture_output=True, check=False,
            ).stdout.strip(),
            "host_platform": platform.platform(),
            "logical_cpu_count": os.cpu_count(),
            "endpoint": "ThreadingHTTPServer on 127.0.0.1; immediate 202 admission then immediate terminal 200",
            "requests_per_repetition": args.requests,
            "warmup_count": args.warmup,
            "measured_count": args.requests - args.warmup,
            "repetitions": args.repetitions,
            "load_generator_concurrency": args.concurrency,
            "target_rates_per_second": args.rates,
            "final_endpoint_counters": state.snapshot(),
            "runs": results,
        }
        (output_dir / "summary.json").write_text(
            json.dumps(summary, indent=2) + "\n", encoding="utf-8"
        )
    finally:
        endpoint.shutdown()
        endpoint.server_close()
        endpoint_thread.join()
    return 0 if all(result["exit_code"] == 0 for result in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
