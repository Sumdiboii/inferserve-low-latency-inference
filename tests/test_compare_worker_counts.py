import argparse
import unittest

from scripts.compare_worker_counts import positive_worker_counts, randomized_worker_order


class WorkerCountComparisonTest(unittest.TestCase):
    def test_worker_counts_require_positive_unique_integers(self):
        self.assertEqual(positive_worker_counts("1,2,4"), [1, 2, 4])
        for value in ("", "0", "1,1", "2,x"):
            with self.subTest(value=value), self.assertRaises(argparse.ArgumentTypeError):
                positive_worker_counts(value)

    def test_order_is_seeded_for_paired_runs(self):
        worker_counts = [1, 2, 4]
        first = randomized_worker_order(worker_counts, seed=13)
        self.assertEqual(first, randomized_worker_order(worker_counts, seed=13))
        self.assertCountEqual(first, worker_counts)


if __name__ == "__main__":
    unittest.main()
