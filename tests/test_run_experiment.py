import hashlib
import json
import tempfile
import unittest
from pathlib import Path

from scripts.run_experiment import (
    aggregate_configuration,
    build_load_generator_command,
    read_server_measurements,
    server_configuration_for_run,
    run_experiment,
)


class ExperimentRunnerTest(unittest.TestCase):
    def test_server_measurement_summary_uses_measured_csv_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            csv_path = Path(directory) / "requests.csv"
            csv_path.write_text(
                "request_index,warmup,server_batch_size,server_queue_wait_ns,"
                "server_batch_wait_ns,server_dispatch_wait_ns,server_execution_ns\n"
                "0,true,8,9000000,8000000,7000000,6000000\n"
                "1,false,2,1000000,0,2000000,3000000\n"
                "2,false,2,3000000,,4000000,5000000\n",
                encoding="utf-8",
            )

            measurements = read_server_measurements(
                csv_path,
                expected_request_count=3,
                expected_warmup_count=1,
            )

        self.assertEqual(measurements["request_row_count"], 3)
        self.assertEqual(measurements["warmup_request_row_count"], 1)
        self.assertEqual(measurements["measured_request_row_count"], 2)
        self.assertEqual(measurements["batch_size_observation_count"], 2)
        self.assertEqual(measurements["measured_rows_without_batch_size"], 0)
        self.assertEqual(measurements["actual_batch_size_histogram"], {"2": 2})
        queue_wait = measurements["server_stage_timings_ms"]["queue_wait"]
        self.assertEqual(queue_wait["mean_ms"], 2.0)
        self.assertEqual(queue_wait["median_ms"], 2.0)
        self.assertEqual(queue_wait["p50_ms"], 1.0)
        self.assertEqual(queue_wait["p95_ms"], 3.0)
        self.assertEqual(queue_wait["minimum_ms"], 1.0)
        self.assertEqual(queue_wait["maximum_ms"], 3.0)
        self.assertEqual(queue_wait["sample_count"], 2)
        self.assertEqual(
            measurements["server_stage_timings_ms"]["batch_wait"]["mean_ms"],
            0.0,
        )
        self.assertEqual(
            measurements["server_stage_timings_ms"]["batch_wait"]["sample_count"],
            1,
        )
        self.assertEqual(
            measurements["server_stage_timings_ms"]["execution"]["mean_ms"],
            4.0,
        )

    def test_server_measurement_summary_rejects_request_count_mismatch(self):
        with tempfile.TemporaryDirectory() as directory:
            csv_path = Path(directory) / "requests.csv"
            csv_path.write_text(
                "warmup,server_batch_size\nfalse,1\nfalse,1\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "expected 3, found 2"):
                read_server_measurements(csv_path, expected_request_count=3)

    def test_server_measurement_summary_rejects_invalid_values(self):
        with tempfile.TemporaryDirectory() as directory:
            csv_path = Path(directory) / "requests.csv"
            csv_path.write_text(
                "warmup,server_batch_size,server_execution_ns\nfalse,0,not-a-time\n",
                encoding="utf-8",
            )
            with self.assertRaisesRegex(ValueError, "server_batch_size must be positive"):
                read_server_measurements(csv_path)

    def test_builds_load_generator_command_with_polling_interval(self):
        command = build_load_generator_command(
            Path("loadgen"),
            {
                "name": "latency-tuned",
                "pattern": "fixed-rate",
                "count": 1100,
                "rate": 500,
                "poll_interval_ms": 1,
            },
            Path("requests.csv"),
        )
        interval_index = command.index("--poll-interval-ms")
        self.assertEqual(command[interval_index + 1], "1")

    def test_rejects_invalid_configured_polling_interval(self):
        for interval in (0, 60_001, True):
            with self.subTest(interval=interval), self.assertRaisesRegex(ValueError, "poll_interval_ms"):
                build_load_generator_command(
                    Path("loadgen"),
                    {"name": "bad-poll", "pattern": "burst", "count": 1,
                     "poll_interval_ms": interval},
                    Path("requests.csv"),
                )

    def make_fake_load_generator(self, directory: Path) -> Path:
        executable = directory / "fake_load_generator.py"
        executable.write_text(
            """#!/usr/bin/env python3
import sys
from pathlib import Path

args = sys.argv[1:]
csv_index = args.index("--csv")
csv_path = Path(args[csv_index + 1])
request_count = int(args[1])
warmup_count = int(args[args.index("--warmup-count") + 1])

fail_after_artifacts = "fail-run" in str(csv_path)

csv_path.parent.mkdir(parents=True, exist_ok=True)
rows = [
    "request_index,scheduled_arrival_ms,completion_ms,error,warmup,success,dispatched,"
    "server_batch_size,server_queue_wait_ns,server_batch_wait_ns,"
    "server_dispatch_wait_ns,server_execution_ns"
]
for index in range(request_count):
    warmup = "true" if index < warmup_count else "false"
    rows.append(
        f"{index},{index * 100},{index * 100 + 10},,{warmup},true,true,"
        f"{1 + index % 2},{(index + 1) * 1000000},500000,"
        f"{(index + 1) * 2000000},{(index + 1) * 3000000}"
    )
csv_path.write_text("\\n".join(rows) + "\\n", encoding="utf-8")
Path(str(csv_path) + ".metadata.json").write_text(
    '{"traffic_pattern": "burst", "build": {"compiler": "fixture", '
    '"operating_system": "fixture"}, "cpu_model": "fixture CPU"}\\n',
    encoding="utf-8",
)
if fail_after_artifacts:
    print("intentional load-generator failure", file=sys.stderr)
    raise SystemExit(7)
""",
            encoding="utf-8",
        )
        executable.chmod(executable.stat().st_mode | 0o111)
        return executable

    def test_two_runs_and_failed_run_are_reported(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = self.make_fake_load_generator(root)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "server": {
                        "backend": "synthetic",
                        "max_batch_size": 1,
                        "max_batch_delay_ms": 0,
                    },
                    "runs": [
                        {"name": "burst-one", "pattern": "burst", "count": 3},
                        {"name": "fixed-two", "pattern": "fixed-rate", "count": 4, "rate": 2},
                        {"name": "fail-run", "pattern": "burst", "count": 1},
                    ],
                }),
                encoding="utf-8",
            )
            results, all_succeeded = run_experiment(config)

            self.assertFalse(all_succeeded)
            self.assertEqual(
                [result["status"] for result in results],
                ["succeeded", "succeeded", "succeeded",
                 "succeeded", "succeeded", "succeeded",
                 "failed", "failed", "failed"],
            )
            self.assertEqual(results[6]["exit_code"], 7)
            self.assertIn("intentional load-generator failure", results[6]["detail"])
            failed_run_dir = root / "results" / "fail-run" / "run-1"
            self.assertTrue((failed_run_dir / "requests.csv").is_file())
            self.assertTrue((failed_run_dir / "requests.csv.metadata.json").is_file())
            self.assertTrue(results[6]["csv_available"])
            self.assertTrue(results[6]["metadata_available"])
            self.assertEqual(results[6]["status"], "failed")
            summary = json.loads(
                (root / "results" / "experiment-summary.json").read_text(encoding="utf-8")
            )
            self.assertEqual(summary["status"], "incomplete")
            self.assertEqual(summary["successful_runs"], 6)
            self.assertEqual(summary["failed_runs"], 3)
            fail_configuration = next(
                item for item in summary["configurations"] if item["name"] == "fail-run"
            )
            self.assertEqual(fail_configuration["status"], "incomplete")
            self.assertEqual(fail_configuration["successful_runs"], 0)
            self.assertEqual(fail_configuration["failed_runs"], 3)
            for name in ("burst-one", "fixed-two"):
                for repetition in range(1, 4):
                    run_dir = root / "results" / name / f"run-{repetition}"
                    self.assertTrue((run_dir / "requests.csv").is_file())
                    self.assertTrue((run_dir / "requests.csv.metadata.json").is_file())
                    metadata = json.loads(
                        (run_dir / "requests.csv.metadata.json").read_text(encoding="utf-8")
                    )
                    self.assertEqual(
                        metadata["backend_identity"],
                        "Synthetic controlled backend (non-model work)",
                    )
                    self.assertEqual(metadata["server_configuration"]["max_batch_size"], 1)
                    self.assertEqual(
                        metadata["server_configuration_status"],
                        "declared in experiment configuration; listening server process not verified",
                    )
                    self.assertRegex(metadata["source_revision"], r"^[0-9a-f]{40,64}$")
                    self.assertIsInstance(metadata["source_tree_dirty"], bool)
                    self.assertRegex(metadata["source_state_sha256"], r"^[0-9a-f]{64}$")
                    self.assertRegex(metadata["experiment_config_sha256"], r"^[0-9a-f]{64}$")
                    self.assertRegex(metadata["run_configuration_sha256"], r"^[0-9a-f]{64}$")
                    self.assertRegex(metadata["load_generator_executable_sha256"], r"^[0-9a-f]{64}$")

    def test_server_configuration_fingerprints_model_and_executable(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            model = root / "model.onnx"
            executable = root / "inferserve"
            model.write_bytes(b"model fixture")
            executable.write_bytes(b"server executable")
            server = server_configuration_for_run(
                {"server": {
                    "backend": "onnx",
                    "model": "model.onnx",
                    "executable": "inferserve",
                    "max_batch_size": 8,
                    "max_batch_delay_ms": 1,
                }},
                {"name": "onnx", "http": {"host": "127.0.0.1", "port": 8080}},
                "onnx",
                root,
            )

        self.assertIsNotNone(server)
        self.assertEqual(server["backend"], "onnx")
        self.assertEqual(server["model_sha256"], hashlib.sha256(b"model fixture").hexdigest())
        self.assertEqual(
            server["executable_sha256"],
            hashlib.sha256(b"server executable").hexdigest(),
        )

    def test_success_without_artifacts_is_failed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = root / "fake.py"
            executable.write_text("#!/usr/bin/env python3\nraise SystemExit(0)\n", encoding="utf-8")
            executable.chmod(executable.stat().st_mode | 0o111)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "runs": [{"name": "missing-artifacts", "pattern": "burst", "count": 1}],
                }),
                encoding="utf-8",
            )
            results, all_succeeded = run_experiment(config)
            self.assertFalse(all_succeeded)
            self.assertEqual(results[0]["status"], "failed")
            self.assertIn("missing-artifacts", results[0]["detail"])

    def test_run_name_selects_only_requested_workload(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = self.make_fake_load_generator(root)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "runs": [
                        {"name": "first", "pattern": "burst", "count": 1},
                        {"name": "second", "pattern": "burst", "count": 1},
                    ],
                }),
                encoding="utf-8",
            )

            results, all_succeeded = run_experiment(config, run_name="second")

            self.assertTrue(all_succeeded)
            self.assertEqual([result["name"] for result in results], ["second"] * 3)
            summary = json.loads((root / "results" / "experiment-summary.json").read_text())
            self.assertEqual([item["name"] for item in summary["configurations"]], ["second"])

            with self.assertRaisesRegex(ValueError, "no run named"):
                run_experiment(config, run_name="missing")

    def test_stale_artifacts_cannot_satisfy_success_check(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = root / "fake.py"
            executable.write_text("#!/usr/bin/env python3\nraise SystemExit(0)\n", encoding="utf-8")
            executable.chmod(executable.stat().st_mode | 0o111)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "runs": [{"name": "stale-artifacts", "pattern": "burst", "count": 1}],
                }),
                encoding="utf-8",
            )
            run_dir = root / "results" / "stale-artifacts" / "run-1"
            run_dir.mkdir(parents=True)
            (run_dir / "requests.csv").write_text("old csv\n", encoding="utf-8")
            (run_dir / "requests.csv.metadata.json").write_text("old metadata\n", encoding="utf-8")

            results, all_succeeded = run_experiment(config)

            self.assertFalse(all_succeeded)
            self.assertEqual(results[0]["status"], "failed")
            self.assertIn("missing artifacts", results[0]["detail"])
            self.assertFalse((run_dir / "requests.csv").exists())
            self.assertFalse((run_dir / "requests.csv.metadata.json").exists())

    def test_directory_creation_failure_does_not_stop_later_runs(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = self.make_fake_load_generator(root)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "runs": [
                        {"name": "blocked-run", "pattern": "burst", "count": 1},
                        {"name": "later-run", "pattern": "burst", "count": 1},
                    ],
                }),
                encoding="utf-8",
            )
            output_dir = root / "results"
            output_dir.mkdir()
            (output_dir / "blocked-run").write_text("blocks directory creation", encoding="utf-8")

            results, all_succeeded = run_experiment(config)

            self.assertFalse(all_succeeded)
            self.assertEqual(
                [result["status"] for result in results],
                ["failed", "failed", "failed", "succeeded", "succeeded", "succeeded"],
            )
            self.assertTrue(results[0]["detail"])
            for repetition in range(1, 4):
                run_dir = output_dir / "later-run" / f"run-{repetition}"
                self.assertTrue((run_dir / "requests.csv").is_file())
                self.assertTrue((run_dir / "requests.csv.metadata.json").is_file())

    def test_aggregates_three_successful_runs_as_median_min_max(self):
        run_results = [
            {
                "status": "succeeded",
                "client_observed_latency_ms": {"p50": 10.0, "p95": 20.0, "p99": 30.0},
                "throughput_requests_per_second": 100.0,
                "actual_batch_size_histogram": {"1": 2},
                "request_row_count": 3,
                "warmup_request_row_count": 0,
                "measured_request_row_count": 3,
                "batch_size_observation_count": 2,
                "server_stage_timings_ms": {
                    "queue_wait": {"mean_ms": 1.0},
                },
            },
            {
                "status": "succeeded",
                "client_observed_latency_ms": {"p50": 20.0, "p95": 30.0, "p99": 40.0},
                "throughput_requests_per_second": 120.0,
                "actual_batch_size_histogram": {"2": 2},
                "request_row_count": 3,
                "warmup_request_row_count": 0,
                "measured_request_row_count": 3,
                "batch_size_observation_count": 2,
                "server_stage_timings_ms": {
                    "queue_wait": {"mean_ms": 3.0},
                },
            },
            {
                "status": "succeeded",
                "client_observed_latency_ms": {"p50": 15.0, "p95": 25.0, "p99": 35.0},
                "throughput_requests_per_second": 110.0,
                "actual_batch_size_histogram": {"1": 1},
                "request_row_count": 3,
                "warmup_request_row_count": 0,
                "measured_request_row_count": 3,
                "batch_size_observation_count": 1,
                "server_stage_timings_ms": {
                    "queue_wait": {"mean_ms": 2.0},
                },
            },
        ]

        summary = aggregate_configuration("three-runs", run_results)

        self.assertEqual(summary["status"], "complete")
        self.assertEqual(summary["successful_runs"], 3)
        self.assertEqual(summary["aggregate"]["client_observed_latency_ms"]["p50"], {
            "median": 15.0,
            "minimum": 10.0,
            "maximum": 20.0,
            "sample_count": 3,
        })
        self.assertEqual(summary["aggregate"]["throughput_requests_per_second"], {
            "median": 110.0,
            "minimum": 100.0,
            "maximum": 120.0,
            "sample_count": 3,
        })
        self.assertEqual(summary["aggregate"]["actual_batch_size_histogram"], {
            "1": 3,
            "2": 2,
        })
        self.assertEqual(summary["aggregate"]["request_row_count"], 9)
        self.assertEqual(summary["aggregate"]["measured_request_row_count"], 9)
        self.assertEqual(summary["aggregate"]["batch_size_observation_count"], 5)
        self.assertEqual(summary["aggregate"]["measured_rows_without_batch_size"], 4)
        self.assertEqual(
            summary["aggregate"]["server_stage_mean_ms_across_runs"]["queue_wait"],
            {"median": 2.0, "minimum": 1.0, "maximum": 3.0, "sample_count": 3},
        )

    def test_incomplete_aggregation_uses_only_successful_runs(self):
        run_results = [
            {
                "status": "succeeded",
                "client_observed_latency_ms": {"p50": 10.0, "p95": 20.0, "p99": 30.0},
                "throughput_requests_per_second": 100.0,
            },
            {"status": "failed", "client_observed_latency_ms": {}, "throughput_requests_per_second": None},
            {
                "status": "succeeded",
                "client_observed_latency_ms": {"p50": 30.0, "p95": 40.0, "p99": 50.0},
                "throughput_requests_per_second": 140.0,
            },
        ]

        summary = aggregate_configuration("two-success", run_results)

        self.assertEqual(summary["status"], "incomplete")
        self.assertEqual(summary["successful_runs"], 2)
        self.assertEqual(summary["aggregate"]["client_observed_latency_ms"]["p50"]["median"], 20.0)
        self.assertEqual(summary["aggregate"]["throughput_requests_per_second"]["median"], 120.0)

    def test_aggregate_rejects_histogram_total_mismatch(self):
        with self.assertRaisesRegex(ValueError, "aggregate batch histogram"):
            aggregate_configuration(
                "inconsistent",
                [{
                    "status": "succeeded",
                    "actual_batch_size_histogram": {"1": 2},
                    "batch_size_observation_count": 1,
                    "request_row_count": 2,
                    "measured_request_row_count": 2,
                    "warmup_request_row_count": 0,
                }],
            )

    def test_machine_summary_artifact_is_written(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = self.make_fake_load_generator(root)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "server": {
                        "backend": "synthetic",
                        "max_batch_size": 1,
                        "max_batch_delay_ms": 0,
                    },
                    "runs": [{"name": "summary-run", "pattern": "burst", "count": 3}],
                }),
                encoding="utf-8",
            )

            _, all_succeeded = run_experiment(config)

            self.assertTrue(all_succeeded)
            summary_path = root / "results" / "experiment-summary.json"
            summary = json.loads(summary_path.read_text(encoding="utf-8"))
            self.assertEqual(summary["status"], "complete")
            self.assertEqual(summary["successful_runs"], 3)
            self.assertEqual(summary["request_row_count"], 9)
            self.assertEqual(summary["warmup_request_row_count"], 0)
            self.assertEqual(summary["measured_request_row_count"], 9)
            self.assertEqual(summary["batch_size_observation_count"], 9)
            self.assertEqual(summary["configurations"][0]["status"], "complete")
            configuration = summary["configurations"][0]
            self.assertIn("client_observed_latency_ms", configuration["aggregate"])
            self.assertNotIn("latency_ms", configuration["aggregate"])
            self.assertEqual(
                configuration["aggregate"]["actual_batch_size_histogram"],
                {"1": 6, "2": 3},
            )
            self.assertEqual(configuration["aggregate"]["request_row_count"], 9)
            self.assertEqual(configuration["aggregate"]["measured_request_row_count"], 9)
            self.assertEqual(configuration["aggregate"]["batch_size_observation_count"], 9)
            self.assertEqual(
                configuration["aggregate"]["server_stage_mean_ms_across_runs"]["queue_wait"],
                {"median": 2.0, "minimum": 2.0, "maximum": 2.0, "sample_count": 3},
            )
            run_summary = configuration["runs"][0]
            self.assertIn("client_observed_latency_ms", run_summary)
            self.assertNotIn("latency_percentiles", run_summary)
            self.assertEqual(
                set(run_summary["client_observed_latency_ms"]),
                {"p50", "p95", "p99"},
            )
            self.assertEqual(run_summary["actual_batch_size_histogram"], {"1": 2, "2": 1})
            self.assertEqual(run_summary["request_row_count"], 3)
            self.assertEqual(run_summary["measured_request_row_count"], 3)
            self.assertEqual(run_summary["batch_size_observation_count"], 3)
            self.assertEqual(
                run_summary["server_stage_timings_ms"]["execution"]["sample_count"],
                3,
            )
            provenance = run_summary["provenance"]
            self.assertEqual(
                provenance["run_configuration"],
                {"name": "summary-run", "pattern": "burst", "count": 3},
            )
            self.assertEqual(provenance["server_configuration"]["backend"], "synthetic")
            self.assertIsNone(provenance["model_sha256"])
            self.assertRegex(provenance["source"]["source_revision"], r"^[0-9a-f]{40,64}$")
            self.assertRegex(provenance["experiment_config_sha256"], r"^[0-9a-f]{64}$")
            self.assertEqual(
                provenance["load_generator_metadata"]["run_configuration"],
                provenance["run_configuration"],
            )
            self.assertEqual(
                provenance["load_generator_metadata"]["build"]["compiler"],
                "fixture",
            )
            self.assertEqual(
                provenance["load_generator_metadata"]["cpu_model"],
                "fixture CPU",
            )

    def test_header_only_csv_is_marked_failed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = root / "fake.py"
            executable.write_text(
                """#!/usr/bin/env python3
import sys
from pathlib import Path
args = sys.argv[1:]
csv_path = Path(args[args.index("--csv") + 1])
csv_path.parent.mkdir(parents=True, exist_ok=True)
csv_path.write_text(
    "request_index,scheduled_arrival_ms,completion_ms,error,warmup\\n",
    encoding="utf-8",
)
Path(str(csv_path) + ".metadata.json").write_text(
    '{"traffic_pattern": "burst"}\\n',
    encoding="utf-8",
)
""",
                encoding="utf-8",
            )
            executable.chmod(executable.stat().st_mode | 0o111)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "runs": [{"name": "header-only", "pattern": "burst", "count": 1}],
                }),
                encoding="utf-8",
            )

            results, all_succeeded = run_experiment(config)

            self.assertFalse(all_succeeded)
            self.assertEqual([result["status"] for result in results], ["failed"] * 3)
            self.assertIn("CSV contains no request records", results[0]["detail"])
            summary = json.loads((root / "results" / "experiment-summary.json").read_text(encoding="utf-8"))
            self.assertEqual(summary["status"], "incomplete")
            self.assertEqual(summary["configurations"][0]["successful_runs"], 0)

    def test_malformed_metadata_json_is_marked_failed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            executable = root / "fake.py"
            executable.write_text(
                """#!/usr/bin/env python3
import sys
from pathlib import Path
args = sys.argv[1:]
csv_path = Path(args[args.index("--csv") + 1])
csv_path.parent.mkdir(parents=True, exist_ok=True)
csv_path.write_text(
    "request_index,scheduled_arrival_ms,completion_ms,error,warmup\\n"
    "0,0,10,,false\\n",
    encoding="utf-8",
)
Path(str(csv_path) + ".metadata.json").write_text("{not-json\\n", encoding="utf-8")
""",
                encoding="utf-8",
            )
            executable.chmod(executable.stat().st_mode | 0o111)
            config = root / "experiment.json"
            config.write_text(
                json.dumps({
                    "load_generator": executable.name,
                    "output_dir": "results",
                    "runs": [{"name": "bad-metadata", "pattern": "burst", "count": 1}],
                }),
                encoding="utf-8",
            )

            results, all_succeeded = run_experiment(config)

            self.assertFalse(all_succeeded)
            self.assertEqual([result["status"] for result in results], ["failed"] * 3)
            self.assertIn("invalid successful run artifacts", results[0]["detail"])
            summary = json.loads((root / "results" / "experiment-summary.json").read_text(encoding="utf-8"))
            self.assertEqual(summary["status"], "incomplete")
            self.assertEqual(summary["configurations"][0]["successful_runs"], 0)

    def test_build_command_supports_all_existing_patterns(self):
        load_generator = Path("/tmp/inferserve_load_generator")
        csv_path = Path("/tmp/requests.csv")
        fixed = build_load_generator_command(
            load_generator,
            {"name": "fixed", "pattern": "fixed-rate", "count": 5, "rate": 2.5},
            csv_path,
        )
        poisson = build_load_generator_command(
            load_generator,
            {"name": "poisson", "pattern": "poisson", "count": 5, "rate": 3, "seed": 42},
            csv_path,
        )
        closed = build_load_generator_command(
            load_generator,
            {"name": "closed", "pattern": "closed-loop", "count": 5},
            csv_path,
        )
        self.assertEqual(fixed[:5], [str(load_generator), "fixed-rate", "5", "2.5", "--warmup-count"])
        self.assertEqual(poisson[1:5], ["poisson", "5", "3.0", "42"])
        self.assertEqual(closed[1:3], ["closed-loop", "5"])

    def test_warmup_count_is_forwarded_and_validated(self):
        load_generator = Path("/tmp/inferserve_load_generator")
        csv_path = Path("/tmp/requests.csv")
        command = build_load_generator_command(
            load_generator,
            {"name": "warmup", "pattern": "fixed-rate", "count": 5, "rate": 2, "warmup_count": 2},
            csv_path,
        )
        self.assertIn("--warmup-count", command)
        self.assertEqual(command[command.index("--warmup-count") + 1], "2")
        with self.assertRaisesRegex(ValueError, "less than"):
            build_load_generator_command(
                load_generator,
                {"name": "invalid", "pattern": "burst", "count": 3, "warmup_count": 3},
                csv_path,
            )

    def test_open_loop_concurrency_is_forwarded_and_validated(self):
        load_generator = Path("/tmp/inferserve_load_generator")
        csv_path = Path("/tmp/requests.csv")
        command = build_load_generator_command(
            load_generator,
            {"name": "parallel", "pattern": "fixed-rate", "count": 5, "rate": 2, "concurrency": 32},
            csv_path,
        )
        self.assertIn("--concurrency", command)
        self.assertEqual(command[command.index("--concurrency") + 1], "32")

    def test_input_size_is_forwarded_and_validated(self):
        load_generator = Path("/tmp/inferserve_load_generator")
        csv_path = Path("/tmp/requests.csv")
        command = build_load_generator_command(
            load_generator,
            {"name": "mlp", "pattern": "fixed-rate", "count": 5, "rate": 10, "input_size": 128},
            csv_path,
        )
        self.assertIn("--input-size", command)
        self.assertEqual(command[command.index("--input-size") + 1], "128")
        for input_size in (0, 4097):
            with self.subTest(input_size=input_size):
                with self.assertRaisesRegex(ValueError, "input_size"):
                    build_load_generator_command(
                        load_generator,
                        {"name": "invalid", "pattern": "burst", "count": 5, "input_size": input_size},
                        csv_path,
                    )

        for concurrency in (0, 65):
            with self.subTest(concurrency=concurrency):
                with self.assertRaisesRegex(ValueError, "concurrency"):
                    build_load_generator_command(
                        load_generator,
                        {
                            "name": "invalid-concurrency",
                            "pattern": "burst",
                            "count": 5,
                            "concurrency": concurrency,
                        },
                        csv_path,
                    )

        with self.assertRaisesRegex(ValueError, "not valid for closed-loop"):
            build_load_generator_command(
                load_generator,
                {"name": "closed", "pattern": "closed-loop", "count": 5, "concurrency": 2},
                csv_path,
            )


if __name__ == "__main__":
    unittest.main()
