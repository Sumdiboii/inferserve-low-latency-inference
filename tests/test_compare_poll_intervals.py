import csv
import tempfile
import unittest
from pathlib import Path

from scripts.compare_poll_intervals import percentile, positive_int_list, read_csv_metrics


class PollIntervalComparisonTest(unittest.TestCase):
    def test_interval_list_requires_positive_values(self):
        self.assertEqual(positive_int_list("1,10,50"), [1, 10, 50])
        with self.assertRaises(Exception):
            positive_int_list("1,0")

    def test_metrics_exclude_warmup_and_report_latency_polling_and_schedule(self):
        rows = [
            {"warmup": "true", "success": "true", "dispatched": "true",
             "completion_ms": "15", "scheduled_arrival_ms": "0", "polling_request_count": "3",
             "tcp_connection_count": "4", "dispatch_lag_ms": "1"},
            {"warmup": "false", "success": "true", "dispatched": "true",
             "completion_ms": "35", "scheduled_arrival_ms": "10", "polling_request_count": "5",
             "tcp_connection_count": "6", "dispatch_lag_ms": "2"},
            {"warmup": "false", "success": "false", "dispatched": "true",
             "completion_ms": "40", "scheduled_arrival_ms": "15", "polling_request_count": "2",
             "tcp_connection_count": "3", "dispatch_lag_ms": "3"},
            {"warmup": "false", "success": "false", "dispatched": "false",
             "completion_ms": "", "scheduled_arrival_ms": "20", "polling_request_count": "0",
             "tcp_connection_count": "0", "dispatch_lag_ms": ""},
        ]
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "requests.csv"
            with path.open("w", newline="", encoding="utf-8") as stream:
                writer = csv.DictWriter(stream, fieldnames=rows[0].keys())
                writer.writeheader()
                writer.writerows(rows)
            metrics = read_csv_metrics(path, warmup_count=1)

        self.assertEqual(metrics["scheduled_arrivals"], 3)
        self.assertEqual(metrics["dispatched"], 2)
        self.assertEqual(metrics["undispatched"], 1)
        self.assertEqual(metrics["failures"], 1)
        self.assertEqual(metrics["polling_requests"], 7)
        self.assertEqual(metrics["scheduled_to_completion_latency_ms"]["p50"], 25.0)
        self.assertEqual(metrics["dispatch_lag_ms_p95"], 3.0)

    def test_percentile_empty_input_is_undefined(self):
        self.assertIsNone(percentile([], 0.95))


if __name__ == "__main__":
    unittest.main()
