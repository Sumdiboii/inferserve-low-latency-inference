#!/usr/bin/env python3
"""Compare ONNX server worker counts with a fixed real-model workload."""

from __future__ import annotations

import argparse
import hashlib
import json
import random
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from scripts.compare_batching import run_once, summarize_condition
from scripts.compare_poll_intervals import percentile


def positive_worker_counts(value: str) -> list[int]:
    try:
        counts = [int(part) for part in value.split(",")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected comma-separated positive worker counts") from error
    if not counts or any(count < 1 for count in counts) or len(set(counts)) != len(counts):
        raise argparse.ArgumentTypeError("worker counts must be positive and unique")
    return counts


def randomized_worker_order(worker_counts: list[int], seed: int) -> list[int]:
    ordered = list(worker_counts)
    random.Random(seed).shuffle(ordered)
    return ordered


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, default=ROOT / "build/release/inferserve")
    parser.add_argument("--load-generator", type=Path, default=ROOT / "build/release/inferserve_load_generator")
    parser.add_argument("--model", type=Path, default=ROOT / "tests/data/mlp_dynamic_batch_128x256x128.onnx")
    parser.add_argument("--output-dir", type=Path, default=ROOT / "experiment-results/phase-d-worker-scaling")
    parser.add_argument("--worker-counts", type=positive_worker_counts, default=positive_worker_counts("1,2,4"))
    parser.add_argument("--requests", type=int, default=1100)
    parser.add_argument("--warmup", type=int, default=100)
    parser.add_argument("--rate", type=int, default=2000)
    parser.add_argument("--repetitions", type=int, default=5)
    parser.add_argument("--concurrency", type=int, default=16)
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
    args.onnx_runtime_version = (
        ROOT / "third_party/onnxruntime-linux-x64-1.20.1/VERSION_NUMBER"
    ).read_text().strip()

    results: list[dict[str, Any]] = []
    for repetition in range(1, args.repetitions + 1):
        for worker_count in randomized_worker_order(args.worker_counts, args.order_seed + repetition):
            worker_args = argparse.Namespace(**vars(args))
            worker_args.server_workers = worker_count
            worker_args.output_dir = args.output_dir / f"workers-{worker_count}"
            result = run_once(worker_args, (1, 0), repetition)
            result["server_worker_count"] = worker_count
            result["condition"] = {"server_worker_count": worker_count}
            results.append(result)

    grouped = {
        worker_count: [run for run in results if run["server_worker_count"] == worker_count]
        for worker_count in args.worker_counts
    }
    comparison = []
    for worker_count in args.worker_counts:
        summary = summarize_condition(grouped[worker_count])
        summary["worker_count"] = worker_count
        summary.pop("condition", None)
        comparison.append(summary)

    reference_count = args.worker_counts[0]
    paired_changes: dict[str, Any] = {}
    for candidate_count in args.worker_counts[1:]:
        metrics: dict[str, Any] = {}
        for metric in ("p50", "p95", "p99"):
            differences = []
            for repetition in range(1, args.repetitions + 1):
                baseline = next(run for run in grouped[reference_count] if run["repetition"] == repetition)
                candidate = next(run for run in grouped[candidate_count] if run["repetition"] == repetition)
                baseline_value = baseline["metrics"]["scheduled_to_completion_latency_ms"][metric]
                candidate_value = candidate["metrics"]["scheduled_to_completion_latency_ms"][metric]
                if baseline_value is not None and candidate_value is not None:
                    differences.append(candidate_value - baseline_value)
            metrics[metric] = {
                "candidate_minus_reference_ms": differences,
                "median_change_ms": percentile(differences, 0.5),
                "range_ms": [min(differences), max(differences)] if differences else None,
            }
        goodput_differences = [
            next(run for run in grouped[candidate_count] if run["repetition"] == repetition)["metrics"][
                "successful_goodput_requests_per_second"
            ] - next(run for run in grouped[reference_count] if run["repetition"] == repetition)["metrics"][
                "successful_goodput_requests_per_second"
            ]
            for repetition in range(1, args.repetitions + 1)
        ]
        paired_changes[str(candidate_count)] = {
            "latency_ms": metrics,
            "goodput_candidate_minus_reference_requests_per_second": goodput_differences,
            "median_goodput_change_requests_per_second": percentile(goodput_differences, 0.5),
        }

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
            "worker_counts": args.worker_counts, "batch_size": 1, "batch_delay_ms": 0,
            "onnx_intra_op_threads": 1, "onnx_inter_op_threads": 1,
            "onnx_execution_mode": "sequential", "input_size": args.input_size,
            "target_rate_per_second": args.rate, "requests_including_warmup": args.requests,
            "warmup_requests": args.warmup, "load_generator_concurrency": args.concurrency,
            "poll_interval_ms": args.poll_interval_ms, "repetitions": args.repetitions,
            "order_seed": args.order_seed,
        },
        "comparison": comparison,
        "paired_worker_count_change": {
            "reference_worker_count": reference_count,
            "candidates": paired_changes,
            "note": "ranges describe paired run variation and are not confidence intervals",
        },
        "runs": results,
    }
    summary_path = args.output_dir / "summary.json"
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(summary_path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
