import argparse
import unittest

from scripts.compare_batching import (
    parse_batch_conditions,
    randomized_condition_order,
    summarize_condition,
)


class BatchingComparisonTest(unittest.TestCase):
    def test_batch_conditions_accept_size_and_delay_pairs(self):
        self.assertEqual(parse_batch_conditions("1:0,8:5"), [(1, 0), (8, 5)])

    def test_batch_conditions_reject_invalid_or_duplicate_pairs(self):
        for value in ("", "0:0", "1:-1", "1:0,1:0", "8", "a:2"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                parse_batch_conditions(value)

    def test_condition_order_is_seeded_for_paired_runs(self):
        conditions = [(1, 0), (4, 2), (8, 5)]
        self.assertEqual(
            randomized_condition_order(conditions, seed=7),
            randomized_condition_order(conditions, seed=7),
        )
        self.assertCountEqual(randomized_condition_order(conditions, seed=7), conditions)

    def test_summary_aggregates_repetitions_and_actual_batches(self):
        runs = [
            {
                "condition": {"max_batch_size": 8, "max_batch_delay_ms": 5},
                "metrics": {
                    "scheduled_to_completion_latency_ms": {"p50": 1.0, "p95": 4.0, "p99": 8.0},
                    "successful_goodput_requests_per_second": 100.0,
                    "server_stage_mean_ms": {"queue_wait": 0.1, "batch_wait": 2.0,
                                             "dispatch_wait": 0.2, "execution": 0.3},
                    "actual_batch_size_histogram": {"4": 4, "8": 8},
                    "scheduled_arrivals": 12,
                    "successes": 12,
                    "failures": 0,
                    "undispatched": 0,
                },
                "server_cpu_percent_of_one_core": 20.0,
                "client_cpu_percent_of_one_core": 15.0,
            },
            {
                "condition": {"max_batch_size": 8, "max_batch_delay_ms": 5},
                "metrics": {
                    "scheduled_to_completion_latency_ms": {"p50": 2.0, "p95": 5.0, "p99": 9.0},
                    "successful_goodput_requests_per_second": 120.0,
                    "server_stage_mean_ms": {"queue_wait": 0.2, "batch_wait": 4.0,
                                             "dispatch_wait": 0.4, "execution": 0.6},
                    "actual_batch_size_histogram": {"8": 8},
                    "scheduled_arrivals": 10,
                    "successes": 8,
                    "failures": 1,
                    "undispatched": 1,
                },
                "server_cpu_percent_of_one_core": 30.0,
                "client_cpu_percent_of_one_core": 25.0,
            },
        ]
        summary = summarize_condition(runs)
        self.assertEqual(summary["median_latency_ms"]["p95"], 4.0)
        self.assertEqual(summary["median_successful_goodput_requests_per_second"], 100.0)
        self.assertEqual(summary["actual_batch_size_histogram"], {"4": 4, "8": 16})
        self.assertEqual(summary["total_scheduled_arrivals"], 22)
        self.assertEqual(summary["total_successes"], 20)
        self.assertEqual(summary["total_failures"], 1)
        self.assertEqual(summary["total_undispatched"], 1)

    def test_summary_rejects_outcomes_that_do_not_reconcile_with_scheduled_arrivals(self):
        run = {
            "condition": {"max_batch_size": 1, "max_batch_delay_ms": 0},
            "metrics": {
                "scheduled_to_completion_latency_ms": {"p50": None, "p95": None, "p99": None},
                "successful_goodput_requests_per_second": None,
                "server_stage_mean_ms": {
                    "queue_wait": None, "batch_wait": None, "dispatch_wait": None, "execution": None,
                },
                "actual_batch_size_histogram": {},
                "scheduled_arrivals": 3,
                "successes": 1,
                "failures": 1,
                "undispatched": 0,
            },
            "server_cpu_percent_of_one_core": None,
            "client_cpu_percent_of_one_core": None,
        }

        with self.assertRaisesRegex(ValueError, "scheduled arrivals do not match"):
            summarize_condition([run])

    def test_summary_rejects_batch_histogram_larger_than_success_count(self):
        run = {
            "condition": {"max_batch_size": 1, "max_batch_delay_ms": 0},
            "metrics": {
                "scheduled_to_completion_latency_ms": {"p50": None, "p95": None, "p99": None},
                "successful_goodput_requests_per_second": None,
                "server_stage_mean_ms": {
                    "queue_wait": None, "batch_wait": None, "dispatch_wait": None, "execution": None,
                },
                "actual_batch_size_histogram": {"1": 2},
                "scheduled_arrivals": 1,
                "successes": 1,
                "failures": 0,
                "undispatched": 0,
            },
            "server_cpu_percent_of_one_core": None,
            "client_cpu_percent_of_one_core": None,
        }

        with self.assertRaisesRegex(ValueError, "batch-size histogram exceeds"):
            summarize_condition([run])


if __name__ == "__main__":
    unittest.main()
