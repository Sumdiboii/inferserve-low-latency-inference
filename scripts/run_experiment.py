#!/usr/bin/env python3
"""Repeatably run load-generator benchmark configurations."""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import re
import subprocess
import sys
from statistics import median
from pathlib import Path
from typing import Any

if __package__:
    from .plot_benchmark_results import load_metrics, nearest_rank
else:
    from plot_benchmark_results import load_metrics, nearest_rank


NAME_PATTERN = re.compile(r"^[A-Za-z0-9][A-Za-z0-9_-]*$")
PATTERNS = {"fixed-rate", "burst", "poisson", "closed-loop"}
RUNS_PER_CONFIGURATION = 3
MAX_OPEN_LOOP_CONCURRENCY = 64
SERVER_STAGE_COLUMNS = {
    "queue_wait": "server_queue_wait_ns",
    "batch_wait": "server_batch_wait_ns",
    "dispatch_wait": "server_dispatch_wait_ns",
    "execution": "server_execution_ns",
}


def resolve_path(value: str, base: Path) -> Path:
    path = Path(value).expanduser()
    return path if path.is_absolute() else (base / path).resolve()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def require_string(run: dict[str, Any], key: str, run_name: str) -> str:
    value = run.get(key)
    if not isinstance(value, str) or not value:
        raise ValueError(f"run '{run_name}': '{key}' must be a non-empty string")
    return value


def require_integer(run: dict[str, Any], key: str, run_name: str) -> int:
    value = run.get(key)
    if isinstance(value, bool) or not isinstance(value, int) or value < 0:
        raise ValueError(f"run '{run_name}': '{key}' must be a non-negative integer")
    return value


def require_number(run: dict[str, Any], key: str, run_name: str) -> float:
    value = run.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise ValueError(f"run '{run_name}': '{key}' must be a number")
    result = float(value)
    if result < 0:
        raise ValueError(f"run '{run_name}': '{key}' must be non-negative")
    return result


def server_configuration_for_run(
    config: dict[str, Any],
    run: dict[str, Any],
    run_name: str,
    repository_root: Path,
) -> dict[str, Any] | None:
    default_server = config.get("server", {})
    run_server = run.get("server", {})
    if not isinstance(default_server, dict) or not isinstance(run_server, dict):
        raise ValueError(f"run '{run_name}': 'server' must be an object")
    server = {**default_server, **run_server}
    if not server:
        return None

    backend = server.get("backend")
    if backend not in ("synthetic", "onnx"):
        raise ValueError(f"run '{run_name}': server 'backend' must be 'synthetic' or 'onnx'")
    model_value = server.get("model")
    model = None
    model_sha256 = None
    if backend == "onnx":
        if not isinstance(model_value, str) or not model_value:
            raise ValueError(f"run '{run_name}': ONNX server configuration requires a model path")
        model_path = resolve_path(model_value, repository_root)
        if not model_path.is_file():
            raise FileNotFoundError(f"run '{run_name}': server model not found: {model_path}")
        model = model_value
        model_sha256 = sha256_file(model_path)
    elif model_value is not None:
        raise ValueError(f"run '{run_name}': synthetic server configuration must not specify a model")

    executable_value = server.get("executable")
    executable = None
    executable_sha256 = None
    if executable_value is not None:
        if not isinstance(executable_value, str) or not executable_value:
            raise ValueError(f"run '{run_name}': server 'executable' must be a non-empty path")
        executable_path = resolve_path(executable_value, repository_root)
        if not executable_path.is_file():
            raise FileNotFoundError(f"run '{run_name}': server executable not found: {executable_path}")
        executable = executable_value
        executable_sha256 = sha256_file(executable_path)

    max_batch_size = server.get("max_batch_size")
    if isinstance(max_batch_size, bool) or not isinstance(max_batch_size, int) or max_batch_size < 1:
        raise ValueError(f"run '{run_name}': server 'max_batch_size' must be a positive integer")
    max_batch_delay_ms = server.get("max_batch_delay_ms")
    if isinstance(max_batch_delay_ms, bool) or not isinstance(max_batch_delay_ms, int) or max_batch_delay_ms < 0:
        raise ValueError(f"run '{run_name}': server 'max_batch_delay_ms' must be a non-negative integer")
    worker_count = server.get("worker_count", 1)
    if isinstance(worker_count, bool) or not isinstance(worker_count, int) or worker_count < 1:
        raise ValueError(f"run '{run_name}': server 'worker_count' must be a positive integer")
    build_type = server.get("build_type")
    if build_type is not None and (not isinstance(build_type, str) or not build_type):
        raise ValueError(f"run '{run_name}': server 'build_type' must be a non-empty string")

    return {
        "backend": backend,
        "executable": executable,
        "executable_sha256": executable_sha256,
        "model": model,
        "model_sha256": model_sha256,
        "max_batch_size": max_batch_size,
        "max_batch_delay_ms": max_batch_delay_ms,
        "worker_count": worker_count,
        "build_type": build_type,
        "onnx_session_options": (
            {
                "intra_op_num_threads": 1,
                "inter_op_num_threads": 1,
                "execution_mode": "sequential",
            }
            if backend == "onnx"
            else None
        ),
    }


def collect_source_provenance(repository_root: Path) -> dict[str, Any]:
    revision = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=repository_root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    ).stdout.decode("utf-8").strip()
    status = subprocess.run(
        ["git", "status", "--porcelain=v1", "--untracked-files=all"],
        cwd=repository_root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    ).stdout
    tracked_diff = subprocess.run(
        ["git", "diff", "HEAD", "--binary"],
        cwd=repository_root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    ).stdout
    untracked = subprocess.run(
        ["git", "ls-files", "--others", "--exclude-standard", "-z"],
        cwd=repository_root,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    ).stdout.decode("utf-8").split("\0")

    fingerprint = hashlib.sha256()
    fingerprint.update(tracked_diff)
    included_untracked: list[str] = []
    for relative_path in untracked:
        if not relative_path:
            continue
        path = Path(relative_path)
        if path.parts[0] in {"build", "experiment-results"}:
            continue
        file_path = repository_root / path
        if not file_path.is_file():
            continue
        included_untracked.append(relative_path)
        fingerprint.update(relative_path.encode("utf-8"))
        fingerprint.update(b"\0")
        with file_path.open("rb") as source:
            for chunk in iter(lambda: source.read(1024 * 1024), b""):
                fingerprint.update(chunk)

    return {
        "source_revision": revision,
        "source_tree_dirty": bool(status),
        "source_state_sha256": fingerprint.hexdigest(),
        "source_untracked_files": included_untracked,
    }


def enrich_metadata_sidecar(
    metadata_path: Path,
    run_configuration: dict[str, Any],
    server_configuration: dict[str, Any] | None,
    source_provenance: dict[str, Any],
    experiment_config_sha256: str,
    run_configuration_sha256: str,
    load_generator_executable_sha256: str,
) -> None:
    with metadata_path.open("r", encoding="utf-8") as source:
        metadata = json.load(source)
    if not isinstance(metadata, dict):
        raise ValueError("metadata sidecar is not a JSON object")

    backend_identities = {
        "onnx": "ONNX Runtime CPU",
        "synthetic": "Synthetic controlled backend (non-model work)",
    }
    metadata["backend_identity"] = (
        backend_identities[server_configuration["backend"]]
        if server_configuration is not None
        else None
    )
    metadata["server_configuration"] = server_configuration
    metadata["run_configuration"] = run_configuration
    metadata["server_configuration_status"] = (
        "declared in experiment configuration; listening server process not verified"
        if server_configuration is not None
        else "not provided in experiment configuration"
    )
    metadata["load_generator_executable_sha256"] = load_generator_executable_sha256
    metadata["provenance_schema_version"] = 1
    metadata.update(source_provenance)
    metadata["experiment_config_sha256"] = experiment_config_sha256
    metadata["run_configuration_sha256"] = run_configuration_sha256
    metadata_path.write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")


def build_load_generator_command(
    load_generator: Path,
    run: dict[str, Any],
    csv_path: Path,
) -> list[str]:
    name = require_string(run, "name", "<unnamed>")
    pattern = require_string(run, "pattern", name)
    if pattern not in PATTERNS:
        raise ValueError(
            f"run '{name}': unsupported pattern '{pattern}'; "
            f"expected one of {', '.join(sorted(PATTERNS))}"
        )

    count = require_integer(run, "count", name)
    command = [str(load_generator), pattern, str(count)]

    if pattern == "fixed-rate":
        command.append(str(require_number(run, "rate", name)))
    elif pattern == "poisson":
        command.append(str(require_number(run, "rate", name)))
        command.append(str(require_integer(run, "seed", name)))

    warmup_count = run.get("warmup_count", 0)
    if isinstance(warmup_count, bool) or not isinstance(warmup_count, int) or warmup_count < 0:
        raise ValueError(f"run '{name}': 'warmup_count' must be a non-negative integer")
    if warmup_count > 0 and warmup_count >= count:
        raise ValueError(f"run '{name}': 'warmup_count' must be less than 'count'")
    command.extend(["--warmup-count", str(warmup_count)])

    if "concurrency" in run:
        if pattern == "closed-loop":
            raise ValueError(f"run '{name}': 'concurrency' is not valid for closed-loop traffic")
        concurrency = require_integer(run, "concurrency", name)
        if not 1 <= concurrency <= MAX_OPEN_LOOP_CONCURRENCY:
            raise ValueError(
                f"run '{name}': 'concurrency' must be between 1 and "
                f"{MAX_OPEN_LOOP_CONCURRENCY}"
            )
        command.extend(["--concurrency", str(concurrency)])

    if "input_size" in run:
        input_size = require_integer(run, "input_size", name)
        if not 1 <= input_size <= 4096:
            raise ValueError(f"run '{name}': 'input_size' must be between 1 and 4096")
        command.extend(["--input-size", str(input_size)])

    if "poll_interval_ms" in run:
        poll_interval_ms = require_integer(run, "poll_interval_ms", name)
        if not 1 <= poll_interval_ms <= 60_000:
            raise ValueError(f"run '{name}': 'poll_interval_ms' must be between 1 and 60000")
        command.extend(["--poll-interval-ms", str(poll_interval_ms)])

    http = run.get("http")
    if http is not None:
        if not isinstance(http, dict):
            raise ValueError(f"run '{name}': 'http' must be an object")
        host = require_string(http, "host", name)
        port = http.get("port")
        if isinstance(port, bool) or not isinstance(port, int) or not 1 <= port <= 65535:
            raise ValueError(f"run '{name}': http port must be an integer from 1 through 65535")
        command.extend(["--http", host, str(port)])

    command.extend(["--csv", str(csv_path)])
    return command


def load_config(config_path: Path) -> tuple[dict[str, Any], list[dict[str, Any]], Path]:
    with config_path.open("r", encoding="utf-8") as source:
        config = json.load(source)
    if not isinstance(config, dict):
        raise ValueError("experiment configuration must be a JSON object")

    runs = config.get("runs")
    if not isinstance(runs, list) or not runs:
        raise ValueError("experiment configuration must contain a non-empty 'runs' array")

    base = config_path.parent
    names: set[str] = set()
    for run in runs:
        if not isinstance(run, dict):
            raise ValueError("each run must be a JSON object")
        name = require_string(run, "name", "<unnamed>")
        if not NAME_PATTERN.fullmatch(name):
            raise ValueError(
                f"run '{name}': name must contain only letters, digits, '-' or '_' "
                "and start with a letter or digit"
            )
        if name in names:
            raise ValueError(f"duplicate run name '{name}'")
        names.add(name)

    return config, runs, base


def metric_summary(values: list[float]) -> dict[str, float | int] | None:
    if not values:
        return None
    return {
        "median": median(values),
        "minimum": min(values),
        "maximum": max(values),
        "sample_count": len(values),
    }


def timing_summary_ms(values_ns: list[int]) -> dict[str, float | int] | None:
    if not values_ns:
        return None
    values_ms = [value / 1_000_000 for value in values_ns]
    p50_ms = nearest_rank(values_ms, 0.50)
    p95_ms = nearest_rank(values_ms, 0.95)
    assert p50_ms is not None and p95_ms is not None
    return {
        "mean_ms": sum(values_ms) / len(values_ms),
        "median_ms": median(values_ms),
        "p50_ms": p50_ms,
        "p95_ms": p95_ms,
        "minimum_ms": min(values_ms),
        "maximum_ms": max(values_ms),
        "sample_count": len(values_ms),
    }


def read_server_measurements(
    csv_path: Path,
    expected_request_count: int | None = None,
    expected_warmup_count: int | None = None,
) -> dict[str, Any]:
    """Summarize server-reported batch sizes and stage durations in a request CSV."""
    batch_sizes: dict[str, int] = {}
    request_row_count = 0
    warmup_request_row_count = 0
    batch_size_observation_count = 0
    stage_samples_ns: dict[str, list[int]] = {
        stage: [] for stage in SERVER_STAGE_COLUMNS
    }

    with csv_path.open("r", newline="", encoding="utf-8") as source:
        reader = csv.DictReader(source)
        if reader.fieldnames is None:
            raise ValueError("CSV has no header")
        for line_number, row in enumerate(reader, start=2):
            if not any((value or "").strip() for value in row.values()):
                continue
            request_row_count += 1
            is_warmup = (row.get("warmup") or "").strip().lower() == "true"
            if is_warmup:
                warmup_request_row_count += 1
                continue

            batch_size_text = (row.get("server_batch_size") or "").strip()
            if batch_size_text:
                try:
                    batch_size = int(batch_size_text)
                except ValueError as error:
                    raise ValueError(
                        f"CSV line {line_number}: invalid server_batch_size"
                    ) from error
                if batch_size <= 0:
                    raise ValueError(
                        f"CSV line {line_number}: server_batch_size must be positive"
                    )
                key = str(batch_size)
                batch_sizes[key] = batch_sizes.get(key, 0) + 1
                batch_size_observation_count += 1

            for stage, column in SERVER_STAGE_COLUMNS.items():
                value_text = (row.get(column) or "").strip()
                if not value_text:
                    continue
                try:
                    value_ns = int(value_text)
                except ValueError as error:
                    raise ValueError(
                        f"CSV line {line_number}: invalid {column}"
                    ) from error
                if value_ns < 0:
                    raise ValueError(
                        f"CSV line {line_number}: {column} must be non-negative"
                    )
                stage_samples_ns[stage].append(value_ns)

    if expected_request_count is not None and request_row_count != expected_request_count:
        raise ValueError(
            "CSV request row count does not match configured count: "
            f"expected {expected_request_count}, found {request_row_count}"
        )
    if expected_warmup_count is not None and warmup_request_row_count != expected_warmup_count:
        raise ValueError(
            "CSV warmup row count does not match configured warmup_count: "
            f"expected {expected_warmup_count}, found {warmup_request_row_count}"
        )
    measured_request_row_count = request_row_count - warmup_request_row_count
    if sum(batch_sizes.values()) != batch_size_observation_count:
        raise ValueError("batch-size histogram count does not match observed batch-size rows")
    if batch_size_observation_count > measured_request_row_count:
        raise ValueError("batch-size observations exceed measured request rows")

    return {
        "request_row_count": request_row_count,
        "warmup_request_row_count": warmup_request_row_count,
        "measured_request_row_count": measured_request_row_count,
        "batch_size_observation_count": batch_size_observation_count,
        "measured_rows_without_batch_size": (
            measured_request_row_count - batch_size_observation_count
        ),
        "actual_batch_size_histogram": dict(
            sorted(batch_sizes.items(), key=lambda item: int(item[0]))
        ),
        "server_stage_timings_ms": {
            stage: timing_summary_ms(values)
            for stage, values in stage_samples_ns.items()
        },
    }


def validate_run_artifacts(csv_path: Path, metadata_path: Path) -> dict[str, Any]:
    with csv_path.open("r", newline="", encoding="utf-8") as source:
        reader = csv.DictReader(source)
        if reader.fieldnames is None:
            raise ValueError("CSV has no header")
        request_records = 0
        for row in reader:
            if any((value or "").strip() for value in row.values()):
                request_records += 1
        if request_records == 0:
            raise ValueError("CSV contains no request records")

    with metadata_path.open("r", encoding="utf-8") as source:
        metadata = json.load(source)
    if not isinstance(metadata, dict):
        raise ValueError("metadata sidecar is not a JSON object")
    return metadata


def aggregate_configuration(
    name: str,
    run_results: list[dict[str, Any]],
) -> dict[str, Any]:
    successful = [result for result in run_results if result["status"] == "succeeded"]
    p50_values: list[float] = []
    p95_values: list[float] = []
    p99_values: list[float] = []
    throughput_values: list[float] = []
    request_row_count = 0
    warmup_request_row_count = 0
    measured_request_row_count = 0
    batch_size_observation_count = 0
    batch_size_histogram: dict[str, int] = {}
    server_stage_run_means: dict[str, list[float]] = {
        stage: [] for stage in SERVER_STAGE_COLUMNS
    }

    for result in successful:
        percentiles = result.get("client_observed_latency_ms", {})
        if percentiles:
            p50_values.append(percentiles["p50"])
            p95_values.append(percentiles["p95"])
            p99_values.append(percentiles["p99"])
        throughput = result.get("throughput_requests_per_second")
        if throughput is not None:
            throughput_values.append(throughput)
        request_row_count += result.get("request_row_count", 0)
        warmup_request_row_count += result.get("warmup_request_row_count", 0)
        measured_request_row_count += result.get("measured_request_row_count", 0)
        batch_size_observation_count += result.get("batch_size_observation_count", 0)
        for size, count in result.get("actual_batch_size_histogram", {}).items():
            batch_size_histogram[size] = batch_size_histogram.get(size, 0) + count
        for stage, summary in result.get("server_stage_timings_ms", {}).items():
            if summary is not None:
                server_stage_run_means[stage].append(summary["mean_ms"])

    if sum(batch_size_histogram.values()) != batch_size_observation_count:
        raise ValueError("aggregate batch histogram does not match batch-size observation total")
    if measured_request_row_count != request_row_count - warmup_request_row_count:
        raise ValueError("aggregate measured request total does not match request and warmup rows")
    if batch_size_observation_count > measured_request_row_count:
        raise ValueError("aggregate batch-size observations exceed measured request rows")

    return {
        "name": name,
        "status": "complete" if len(successful) == RUNS_PER_CONFIGURATION else "incomplete",
        "expected_runs": RUNS_PER_CONFIGURATION,
        "successful_runs": len(successful),
        "failed_runs": len(run_results) - len(successful),
        "runs": run_results,
        "aggregate": {
            "client_observed_latency_ms": {
                "p50": metric_summary(p50_values),
                "p95": metric_summary(p95_values),
                "p99": metric_summary(p99_values),
            },
            "throughput_requests_per_second": metric_summary(throughput_values),
            "request_row_count": request_row_count,
            "warmup_request_row_count": warmup_request_row_count,
            "measured_request_row_count": measured_request_row_count,
            "batch_size_observation_count": batch_size_observation_count,
            "measured_rows_without_batch_size": (
                measured_request_row_count - batch_size_observation_count
            ),
            "actual_batch_size_histogram": dict(
                sorted(batch_size_histogram.items(), key=lambda item: int(item[0]))
            ),
            "server_stage_mean_ms_across_runs": {
                stage: metric_summary(values)
                for stage, values in server_stage_run_means.items()
            },
        },
    }


def run_experiment(
    config_path: Path,
    load_generator_override: Path | None = None,
    output_dir_override: Path | None = None,
    run_name: str | None = None,
) -> tuple[list[dict[str, Any]], bool]:
    config, runs, config_base = load_config(config_path)
    if run_name is not None:
        runs = [run for run in runs if run.get("name") == run_name]
        if not runs:
            raise ValueError(f"experiment configuration has no run named '{run_name}'")
    repository_root = Path(__file__).resolve().parent.parent
    source_provenance = collect_source_provenance(repository_root)
    experiment_config_sha256 = hashlib.sha256(config_path.read_bytes()).hexdigest()
    run_contexts: dict[str, tuple[dict[str, Any] | None, dict[str, Any], str]] = {}
    for run in runs:
        name = require_string(run, "name", "<unnamed>")
        server_configuration = server_configuration_for_run(config, run, name, repository_root)
        if "http" in run and server_configuration is None:
            print(
                f"Warning: run '{name}' has no server configuration; "
                "server metadata will remain null"
            )
        effective_configuration = json.dumps(
            {"run": run, "server_configuration": server_configuration},
            sort_keys=True,
            separators=(",", ":"),
        ).encode("utf-8")
        run_contexts[name] = (
            server_configuration,
            run,
            hashlib.sha256(effective_configuration).hexdigest(),
        )

    load_generator_value = (
        str(load_generator_override)
        if load_generator_override is not None
        else config.get("load_generator", "build/debug/inferserve_load_generator")
    )
    if not isinstance(load_generator_value, str) or not load_generator_value:
        raise ValueError("'load_generator' must be a non-empty string")
    if load_generator_override is not None:
        load_generator = resolve_path(load_generator_value, Path.cwd())
    else:
        load_generator = resolve_path(load_generator_value, config_base)

    output_value = config.get("output_dir", "experiment-results")
    if not isinstance(output_value, str) or not output_value:
        raise ValueError("'output_dir' must be a non-empty string")
    if output_dir_override is not None:
        output_dir = resolve_path(str(output_dir_override), Path.cwd())
    else:
        output_dir = resolve_path(output_value, config_base)

    if not load_generator.is_file():
        raise FileNotFoundError(f"load generator executable not found: {load_generator}")
    load_generator_executable_sha256 = sha256_file(load_generator)

    results: list[dict[str, Any]] = []
    configurations: list[dict[str, Any]] = []
    all_succeeded = True
    for run in runs:
        name = require_string(run, "name", "<unnamed>")
        configuration_results: list[dict[str, Any]] = []
        for repetition in range(1, RUNS_PER_CONFIGURATION + 1):
            run_dir = output_dir / name / f"run-{repetition}"
            csv_path = run_dir / "requests.csv"
            metadata_path = Path(str(csv_path) + ".metadata.json")
            detail = ""
            client_observed_latency_ms: dict[str, float] = {}
            throughput: float | None = None
            server_measurements: dict[str, Any] = {
                "request_row_count": 0,
                "warmup_request_row_count": 0,
                "measured_request_row_count": 0,
                "batch_size_observation_count": 0,
                "measured_rows_without_batch_size": 0,
                "actual_batch_size_histogram": {},
                "server_stage_timings_ms": {
                    stage: None for stage in SERVER_STAGE_COLUMNS
                },
            }
            server_configuration, run_configuration, run_configuration_sha256 = run_contexts[name]
            run_provenance: dict[str, Any] = {
                "run_configuration": run_configuration,
                "server_configuration": server_configuration,
                "model_sha256": (
                    server_configuration.get("model_sha256")
                    if server_configuration is not None
                    else None
                ),
                "source": source_provenance,
                "experiment_config_sha256": experiment_config_sha256,
                "run_configuration_sha256": run_configuration_sha256,
                "load_generator_executable_sha256": load_generator_executable_sha256,
                "load_generator_metadata": None,
            }

            try:
                run_dir.mkdir(parents=True, exist_ok=True)
                for artifact in (csv_path, metadata_path):
                    if artifact.exists():
                        artifact.unlink()
                command = build_load_generator_command(load_generator, run, csv_path)
                completed = subprocess.run(
                    command,
                    cwd=repository_root,
                    text=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    check=False,
                )
                missing = [
                    str(path)
                    for path in (csv_path, metadata_path)
                    if not path.is_file()
                ]
                if completed.returncode == 0 and not missing:
                    status = "succeeded"
                    try:
                        enrich_metadata_sidecar(
                            metadata_path,
                            run_configuration,
                            server_configuration,
                            source_provenance,
                            experiment_config_sha256,
                            run_configuration_sha256,
                            load_generator_executable_sha256,
                        )
                        run_provenance["load_generator_metadata"] = validate_run_artifacts(
                            csv_path, metadata_path
                        )
                        server_measurements = read_server_measurements(
                            csv_path,
                            expected_request_count=require_integer(run, "count", name),
                            expected_warmup_count=require_integer(
                                {"warmup_count": run.get("warmup_count", 0)},
                                "warmup_count",
                                name,
                            ),
                        )
                        latencies, throughput = load_metrics(csv_path)
                        if latencies:
                            client_observed_latency_ms = {
                                "p50": nearest_rank(latencies, 0.50),
                                "p95": nearest_rank(latencies, 0.95),
                                "p99": nearest_rank(latencies, 0.99),
                            }
                            client_observed_latency_ms = {
                                key: value
                                for key, value in client_observed_latency_ms.items()
                                if value is not None
                            }
                        else:
                            client_observed_latency_ms = {}
                    except (OSError, ValueError) as error:
                        status = "failed"
                        detail = f"invalid successful run artifacts: {error}"
                else:
                    status = "failed"
                    detail = completed.stderr.strip()
                    if not detail:
                        detail = f"missing artifacts: {', '.join(missing)}" if missing else "load generator failed"
                    client_observed_latency_ms = {}
                    throughput = None
            except (ValueError, OSError) as error:
                completed = None
                missing = []
                status = "failed"
                all_succeeded = False
                detail = str(error)
                client_observed_latency_ms = {}
                throughput = None

            if status == "failed":
                all_succeeded = False

            result: dict[str, Any] = {
                "name": name,
                "repetition": repetition,
                "status": status,
                "csv": str(csv_path),
                "metadata": str(metadata_path),
                "csv_available": csv_path.is_file(),
                "metadata_available": metadata_path.is_file(),
                "client_observed_latency_ms": client_observed_latency_ms,
                "throughput_requests_per_second": throughput if status == "succeeded" else None,
                "detail": detail,
                "provenance": run_provenance,
                **server_measurements,
            }
            if completed is not None:
                result["exit_code"] = completed.returncode
            results.append(result)
            configuration_results.append(result)

        configurations.append(aggregate_configuration(name, configuration_results))

    successful_runs = sum(
        1 for result in results if result["status"] == "succeeded"
    )
    failed_runs = len(results) - successful_runs
    summary = {
        "status": "complete" if not failed_runs else "incomplete",
        "expected_runs_per_configuration": RUNS_PER_CONFIGURATION,
        "configuration_count": len(runs),
        "successful_runs": successful_runs,
        "failed_runs": failed_runs,
        "request_row_count": sum(
            configuration["aggregate"]["request_row_count"]
            for configuration in configurations
        ),
        "warmup_request_row_count": sum(
            configuration["aggregate"]["warmup_request_row_count"]
            for configuration in configurations
        ),
        "measured_request_row_count": sum(
            configuration["aggregate"]["measured_request_row_count"]
            for configuration in configurations
        ),
        "batch_size_observation_count": sum(
            configuration["aggregate"]["batch_size_observation_count"]
            for configuration in configurations
        ),
        "configurations": configurations,
    }
    summary_path = output_dir / "experiment-summary.json"
    summary_path.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f"Summary: {summary_path}")

    return results, all_succeeded


def print_results(results: list[dict[str, Any]]) -> None:
    for result in results:
        label = "SUCCEEDED" if result["status"] == "succeeded" else "FAILED"
        print(f"[{label}] {result['name']} run-{result['repetition']}")
        print(f"  CSV:      {result['csv']}")
        print(f"  Metadata: {result['metadata']}")
        if result["status"] == "failed":
            exit_code = result.get("exit_code")
            print(f"  Exit code: {exit_code if exit_code is not None else 'n/a'}")
            if result["detail"]:
                print(f"  Error: {result['detail']}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("config", type=Path, help="JSON experiment configuration")
    parser.add_argument("--load-generator", type=Path, help="Override the load-generator executable")
    parser.add_argument("--output-dir", type=Path, help="Override the configured output directory")
    parser.add_argument("--run-name", help="Run only the named workload from the configuration")
    arguments = parser.parse_args()

    config_path = arguments.config.resolve()
    try:
        results, all_succeeded = run_experiment(
            config_path,
            arguments.load_generator,
            arguments.output_dir,
            arguments.run_name,
        )
    except (OSError, json.JSONDecodeError, ValueError) as error:
        print(f"FAILED: {error}", file=sys.stderr)
        return 1

    print_results(results)
    return 0 if all_succeeded else 1


if __name__ == "__main__":
    raise SystemExit(main())
