import csv
import tempfile
import unittest
from pathlib import Path

from scripts.calibrate_load_generator import EndpointState, percentile, read_csv_metrics


class CalibrationMetricsTest(unittest.TestCase):
    def test_endpoint_state_counts_submissions_polls_and_protocol_errors(self):
        state = EndpointState()
        self.assertEqual(state.submit(), 1)
        state.poll()
        state.unexpected()
        state.response_write_failed()

        self.assertEqual(
            state.snapshot(),
            {
                "inference_submissions": 1,
                "completion_polls": 1,
                "unexpected_requests": 1,
                "response_write_failures": 1,
            },
        )

    def test_csv_metrics_separate_warmup_dispatched_failures_and_undispatched(self):
        fields = [
            "warmup", "dispatched", "success", "dispatch_lag_ms",
            "completion_ms", "scheduled_arrival_ms",
        ]
        rows = [
            {"warmup": "true", "dispatched": "true", "success": "true",
             "dispatch_lag_ms": "0", "completion_ms": "5", "scheduled_arrival_ms": "0"},
            {"warmup": "false", "dispatched": "true", "success": "true",
             "dispatch_lag_ms": "2", "completion_ms": "15", "scheduled_arrival_ms": "10"},
            {"warmup": "false", "dispatched": "true", "success": "false",
             "dispatch_lag_ms": "4", "completion_ms": "", "scheduled_arrival_ms": "20"},
            {"warmup": "false", "dispatched": "false", "success": "false",
             "dispatch_lag_ms": "", "completion_ms": "", "scheduled_arrival_ms": "30"},
        ]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "requests.csv"
            with path.open("w", newline="", encoding="utf-8") as output:
                writer = csv.DictWriter(output, fieldnames=fields)
                writer.writeheader()
                writer.writerows(rows)

            metrics = read_csv_metrics(path, warmup_count=1)

        self.assertEqual(metrics["total_rows"], 4)
        self.assertEqual(metrics["warmup_rows"], 1)
        self.assertEqual(metrics["measured_scheduled_arrivals"], 3)
        self.assertEqual(metrics["measured_dispatched_callbacks"], 2)
        self.assertEqual(metrics["measured_successes"], 1)
        self.assertEqual(metrics["measured_failures"], 1)
        self.assertEqual(metrics["measured_undispatched"], 1)
        self.assertEqual(metrics["dispatch_lag_ms_p95"], 4.0)
        self.assertEqual(metrics["completion_latency_ms_p50"], 5.0)

    def test_percentile_uses_nearest_rank_and_empty_is_undefined(self):
        self.assertEqual(percentile([4.0, 1.0, 3.0, 2.0], 0.75), 3.0)
        self.assertIsNone(percentile([], 0.95))


if __name__ == "__main__":
    unittest.main()
