#!/usr/bin/env python3
"""Compare real-model batching policies under paired fixed-rate HTTP runs."""

from __future__ import annotations

import argparse
import hashlib
import json
import random
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from scripts.compare_poll_intervals import (
    percentile,
    read_csv_metrics,
    read_process_cpu_seconds,
    reserve_local_port,
    wait_for_server,
)


def parse_batch_conditions(value: str) -> list[tuple[int, int]]:
    """Parse unique max-batch-size:delay-ms conditions."""
    conditions: list[tuple[int, int]] = []
    try:
        for part in value.split(","):
            batch_size_text, delay_text = part.split(":", maxsplit=1)
            batch_size, delay_ms = int(batch_size_text), int(delay_text)
            if batch_size < 1 or delay_ms < 0:
                raise ValueError
            conditions.append((batch_size, delay_ms))
    except ValueError as error:
        raise argparse.ArgumentTypeError(
            "expected unique positive-size:non-negative-delay pairs, e.g. 1:0,8:5"
        ) from error
    if not conditions or len(set(conditions)) != len(conditions):
        raise argparse.ArgumentTypeError("batch conditions must be non-empty and unique")
    return conditions


def randomized_condition_order(conditions: list[tuple[int, int]], seed: int) -> list[tuple[int, int]]:
    ordered = list(conditions)
    random.Random(seed).shuffle(ordered)
    return ordered


def run_once(args: argparse.Namespace, condition: tuple[int, int], repetition: int) -> dict[str, Any]:
    max_batch_size, max_batch_delay_ms = condition
    condition_name = f"batch-{max_batch_size}-delay-{max_batch_delay_ms}ms"
    run_name = f"{condition_name}-run-{repetition}"
    run_dir = args.output_dir / run_name
    run_dir.mkdir(parents=True, exist_ok=True)
    csv_path = run_dir / "requests.csv"
    port = reserve_local_port()
    server_log = (run_dir / "server.log").open("w", encoding="utf-8")
    server = subprocess.Popen(
        [
            str(args.server), str(port), "--backend", "onnx", "--model", str(args.model),
            "--worker-count", str(args.server_workers),
            "--max-batch-size", str(max_batch_size),
            "--max-batch-delay-ms", str(max_batch_delay_ms),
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
                "--poll-interval-ms", str(args.poll_interval_ms), "--http", "127.0.0.1", str(port),
                "--input-size", str(args.input_size), "--csv", str(csv_path),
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
        goodput_match = re.search(r"successful goodput .*?: ([0-9.]+) requests/s", completed.stdout)
        metrics = read_csv_metrics(csv_path, args.warmup)
        metrics["successful_goodput_requests_per_second"] = (
            float(goodput_match.group(1)) if goodput_match else None
        )
        result = {
            "name": run_name,
            "condition": {"max_batch_size": max_batch_size, "max_batch_delay_ms": max_batch_delay_ms},
            "repetition": repetition,
            "backend": "onnx",
            "model": str(args.model),
            "model_sha256": args.model_sha256,
            "onnx_runtime_version": args.onnx_runtime_version,
            "build_type": args.build_type,
            "input_size": args.input_size,
            "target_rate_per_second": args.rate,
            "requests_including_warmup": args.requests,
            "warmup_requests": args.warmup,
            "poll_interval_ms": args.poll_interval_ms,
            "load_generator_concurrency": args.concurrency,
            "server_worker_count": args.server_workers,
            "wall_duration_seconds": elapsed,
            "server_cpu_seconds": server_cpu,
            "server_cpu_percent_of_one_core": (
                100.0 * server_cpu / elapsed if server_cpu is not None and elapsed > 0 else None
            ),
            "client_cpu_percent_of_one_core": (
                float(client_cpu_match.group(1)) if client_cpu_match else None
            ),
            "load_generator_exit_code": completed.returncode,
            "csv": str(csv_path.relative_to(args.output_dir)),
            "metrics": metrics,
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


def summarize_condition(runs: list[dict[str, Any]]) -> dict[str, Any]:
    if not runs:
        raise ValueError("cannot summarize a batch condition without runs")

    for run in runs:
        metrics = run["metrics"]
        outcome_count = metrics["successes"] + metrics["failures"] + metrics["undispatched"]
        if metrics["scheduled_arrivals"] != outcome_count:
            raise ValueError("scheduled arrivals do not match successes, failures, and undispatched")
        batch_observations = sum(metrics["actual_batch_size_histogram"].values())
        if batch_observations > metrics["successes"]:
            raise ValueError("batch-size histogram exceeds successful inference count")

    metric_names = ("p50", "p95", "p99")
    latency = {
        key: percentile(
            [run["metrics"]["scheduled_to_completion_latency_ms"][key] for run in runs
             if run["metrics"]["scheduled_to_completion_latency_ms"][key] is not None],
            0.5,
        )
        for key in metric_names
    }
    return {
        "condition": runs[0]["condition"],
        "repetitions": len(runs),
        "median_latency_ms": latency,
        "median_successful_goodput_requests_per_second": percentile(
            [run["metrics"]["successful_goodput_requests_per_second"] for run in runs
             if run["metrics"]["successful_goodput_requests_per_second"] is not None], 0.5
        ),
        "median_server_cpu_percent_of_one_core": percentile(
            [run["server_cpu_percent_of_one_core"] for run in runs
             if run["server_cpu_percent_of_one_core"] is not None], 0.5
        ),
        "median_client_cpu_percent_of_one_core": percentile(
            [run["client_cpu_percent_of_one_core"] for run in runs
             if run["client_cpu_percent_of_one_core"] is not None], 0.5
        ),
        "median_server_stage_mean_ms_per_request": {
            stage: percentile(
                [run["metrics"]["server_stage_mean_ms"][stage] for run in runs
                 if run["metrics"]["server_stage_mean_ms"][stage] is not None], 0.5
            )
            for stage in ("queue_wait", "batch_wait", "dispatch_wait", "execution")
        },
        "actual_batch_size_histogram": {
            str(size): sum(
                run["metrics"]["actual_batch_size_histogram"].get(str(size), 0) for run in runs
            )
            for size in sorted({
                int(size) for run in runs for size in run["metrics"]["actual_batch_size_histogram"]
            })
        },
        "total_scheduled_arrivals": sum(run["metrics"]["scheduled_arrivals"] for run in runs),
        "total_successes": sum(run["metrics"]["successes"] for run in runs),
        "total_failures": sum(run["metrics"]["failures"] for run in runs),
        "total_undispatched": sum(run["metrics"]["undispatched"] for run in runs),
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=ROOT / "build/release/inferserve")
    parser.add_argument("--load-generator", type=Path, default=ROOT / "build/release/inferserve_load_generator")
    parser.add_argument("--model", type=Path, default=ROOT / "tests/data/mlp_dynamic_batch_128x256x128.onnx")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "experiment-results/phase-d-batching")
    parser.add_argument("--conditions", type=parse_batch_conditions, default=parse_batch_conditions("1:0,8:5"))
    parser.add_argument("--requests", type=int, default=1100)
    parser.add_argument("--warmup", type=int, default=100)
    parser.add_argument("--rate", type=int, default=2000)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--concurrency", type=int, default=16)
    parser.add_argument("--server-workers", type=int, default=1)
    parser.add_argument("--poll-interval-ms", type=int, default=1)
    parser.add_argument("--input-size", type=int, default=128)
    parser.add_argument("--build-type", default="Release")
    parser.add_argument("--order-seed", type=int, default=20261208)
    args = parser.parse_args()
    args.server = args.server.resolve()
    args.load_generator = args.load_generator.resolve()
    args.model = args.model.resolve()
    args.output_dir = args.output_dir.resolve()
    if not args.server.is_file() or not args.load_generator.is_file() or not args.model.is_file():
        parser.error("server, load-generator, and ONNX model files must exist")
    if args.requests <= 1 or not 0 <= args.warmup < args.requests:
        parser.error("requests must exceed one and warmup must be in [0, requests)")
    if args.rate <= 0 or args.repetitions <= 0 or args.concurrency <= 0:
        parser.error("rate, repetitions, and concurrency must be positive")
    if args.poll_interval_ms <= 0 or not 1 <= args.input_size <= 4096:
        parser.error("poll interval and input size must be positive (input size max is 4096)")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    args.model_sha256 = hashlib.sha256(args.model.read_bytes()).hexdigest()
    args.onnx_runtime_version = (ROOT / "third_party/onnxruntime-linux-x64-1.20.1/VERSION_NUMBER").read_text().strip()

    results: list[dict[str, Any]] = []
    for repetition in range(1, args.repetitions + 1):
        for condition in randomized_condition_order(args.conditions, args.order_seed + repetition):
            results.append(run_once(args, condition, repetition))

    grouped = {
        condition: [run for run in results if tuple(run["condition"].values()) == condition]
        for condition in args.conditions
    }
    reference = args.conditions[0]
    paired_changes = {}
    for condition in args.conditions[1:]:
        changes = {}
        for metric in ("p50", "p95", "p99"):
            differences = []
            for repetition in range(1, args.repetitions + 1):
                baseline = next(run for run in grouped[reference] if run["repetition"] == repetition)
                candidate = next(run for run in grouped[condition] if run["repetition"] == repetition)
                baseline_value = baseline["metrics"]["scheduled_to_completion_latency_ms"][metric]
                candidate_value = candidate["metrics"]["scheduled_to_completion_latency_ms"][metric]
                if baseline_value is not None and candidate_value is not None:
                    differences.append(candidate_value - baseline_value)
            changes[metric] = {
                "candidate_minus_reference_ms": differences,
                "median_change_ms": percentile(differences, 0.5),
                "range_ms": [min(differences), max(differences)] if differences else None,
            }
        paired_changes[f"{condition[0]}:{condition[1]}"] = changes

    source_revision = subprocess.run(
        ["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True, check=True
    ).stdout.strip()
    source_tree_dirty = bool(subprocess.run(
        ["git", "status", "--porcelain=v1", "--untracked-files=all"],
        cwd=ROOT, capture_output=True, text=True, check=True,
    ).stdout)
    summary = {
        "source_revision": source_revision,
        "source_tree_dirty": source_tree_dirty,
        "server_and_client_share_host": True,
        "configuration": {
            "backend": "onnx", "model": str(args.model), "model_sha256": args.model_sha256,
            "onnx_runtime_version": args.onnx_runtime_version, "build_type": args.build_type,
            "worker_count": args.server_workers, "onnx_intra_op_threads": 1,
            "onnx_inter_op_threads": 1, "onnx_execution_mode": "sequential",
            "input_size": args.input_size, "target_rate_per_second": args.rate,
            "requests_including_warmup": args.requests, "warmup_requests": args.warmup,
            "load_generator_concurrency": args.concurrency,
            "poll_interval_ms": args.poll_interval_ms, "repetitions": args.repetitions,
            "conditions": [{"max_batch_size": size, "max_batch_delay_ms": delay}
                           for size, delay in args.conditions],
            "order_seed": args.order_seed,
        },
        "comparison": [summarize_condition(grouped[condition]) for condition in args.conditions],
        "paired_candidate_minus_reference_latency": {
            "reference_condition": {"max_batch_size": reference[0], "max_batch_delay_ms": reference[1]},
            "candidates": paired_changes,
            "note": "ranges describe paired run variation and are not confidence intervals",
        },
        "runs": results,
    }
    (args.output_dir / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(args.output_dir / "summary.json")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
