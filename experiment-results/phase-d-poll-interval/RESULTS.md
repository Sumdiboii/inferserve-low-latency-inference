# Phase D: Polling interval comparison on the real MLP

## Question and method

This experiment checks whether a shorter HTTP completion polling interval
reduces client-observed tail latency on the same real-model workload as the
Phase D baseline. It changes only the polling interval: 1 ms candidate versus
10 ms reference. Both use the checked-in MLP, Release server, one server
worker, ONNX intra-op/inter-op threads 1/1, sequential graph execution,
batch size 1 with no batch delay, 500 scheduled arrivals/sec, 16 client
workers, 1,100 requests per run (100 warmup), and 128 input values.

There were five paired repetitions, with condition order randomized within
each pair using seed 20261208. Each condition ran on loopback on the same host:
12th Gen Intel Core i5-1235U, 12 logical CPUs, Linux kernel 7.0.0-38-generic,
GCC 15.2.0, C++20, ONNX Runtime 1.20.1. The server was not CPU-pinned. Model
SHA-256 is `76704be8c21aea2e5a9f8a9595dfa49d8cc6d4e960187ff4f01f7558bcfcf8c5`.
The run summary records source revision, dirty-tree state, per-run CPU, model
hash, stage timings, and all request results.

## Results

Each condition completed 5,000 measured requests across five runs, with zero
failures and zero undispatched arrivals. Actual batch size was one for all
requests.

| Median across runs | 1 ms polling | 10 ms polling | Paired change, 1 ms minus 10 ms |
| --- | ---: | ---: | ---: |
| Client-observed p50 | 0.806 ms | 0.781 ms | +0.045 ms median; range -0.008 to +0.233 ms |
| Client-observed p95 | 2.822 ms | 10.657 ms | -7.835 ms median; range -8.341 to -7.469 ms |
| Client-observed p99 | 5.611 ms | 13.345 ms | -7.734 ms median; range -7.804 to -7.006 ms |
| Server execution mean/request | 0.077 ms | 0.067 ms | No evidence of a model-execution improvement |
| Server CPU (% of one core) | 19.46% | 18.10% | +1.36 percentage points |
| Client CPU (% of one core) | 24.81% | 23.29% | +1.53 percentage points |
| Poll requests/dispatched inference | 1.095 | 1.089 | Similar in this workload |
| TCP connections/dispatched inference | 2.095 | 2.089 | Similar; one connection per HTTP exchange |

The paired p95 reduction is about 73.5%, and p99 is about 58.0%. Those gains
were present in all five pairs. The observed ranges describe these five runs;
they are not confidence intervals. The p50 did not improve, and backend
execution time did not improve. This is a client-visible tail-latency gain
from polling sooner, not faster inference. CPU rose slightly, while measured
poll and connection counts stayed nearly unchanged because the workload
usually needed only one completion poll.

This is a useful tuning result for this short, local MLP workload. It does not
establish a universal default or server capacity. The 1 ms interval is a
reasonable low-latency option when the measured client CPU increase is
acceptable; retain 10 ms as the general default pending additional workloads.

## Artifacts and reproduction

`summary.json` contains per-run and paired measurements. Each run directory
contains raw request CSV, generated metadata sidecar, server log, and captured
load-generator output. Reproduce from the repository root with:

```sh
python3 scripts/compare_poll_intervals.py \
  --intervals-ms 1,10 --requests 1100 --warmup 100 --rate 500 \
  --repetitions 5 --concurrency 16 --server-workers 1 \
  --max-batch-size 1 --max-batch-delay-ms 0 --backend onnx \
  --model tests/data/mlp_dynamic_batch_128x256x128.onnx --input-size 128 \
  --build-type Release \
  --output-dir experiment-results/phase-d-poll-interval
```
