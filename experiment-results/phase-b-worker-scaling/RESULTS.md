# Phase B worker-count scaling

## Method

The Release server used the dynamic-batch Identity ONNX fixture with
`max_batch_size=1` and `max_batch_delay_ms=0`. Each load used fixed-rate
open-loop HTTP traffic with 100 warmup requests, three measured repetitions,
and inference worker counts of 1, 2, 4, and 8. Offered rates were 5,000 and
10,000 requests/s. Load-generator concurrency was held at 16 within the
5,000-rate set and 32 within the 10,000-rate set. All runs used the same
12th Gen Intel Core i5-1235U host (12 logical CPUs).

ONNX Runtime settings were identical in every run: intra-op threads 1,
inter-op threads 1, and sequential execution. The backend mutex serializes
calls into the shared session, as required by the TSan findings documented in
[`ARCHITECTURE.md`](../../docs/ARCHITECTURE.md). Thus these runs measure the
whole serving path around one serialized ONNX execution path; they do not
measure parallel ONNX inference.

The two configuration files preserve the exact settings used at each load
rate: [5,000 requests/s](../../experiments/phase-b-worker-scaling-5000.json)
and [10,000 requests/s](../../experiments/phase-b-worker-scaling.json).
Per-request CSVs and metadata sidecars are retained alongside the aggregate
[`experiment-summary.json`](./experiment-summary.json).

## Results

Values below are medians across the three repetitions. Latency is client
observed from scheduled arrival through completion polling. The 10 ms polling
interval contributes to the upper tail.

| Offered rate (req/s) | Inference workers | Goodput (req/s) | p50 (ms) | p95 (ms) | p99 (ms) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 5,000 | 1 | 4,999.2 | 0.247 | 3.856 | 11.961 |
| 5,000 | 2 | 4,988.7 | 0.245 | 2.036 | 11.037 |
| 5,000 | 4 | 4,969.9 | 0.232 | 1.907 | 11.202 |
| 5,000 | 8 | 4,999.1 | 0.248 | 1.091 | 10.972 |
| 10,000 | 1 | 9,895.6 | 0.212 | 6.552 | 12.867 |
| 10,000 | 2 | 9,997.6 | 0.206 | 3.796 | 11.376 |
| 10,000 | 4 | 9,948.0 | 0.202 | 3.238 | 11.138 |
| 10,000 | 8 | 9,924.5 | 0.205 | 1.636 | 10.618 |

All 24 measured repetitions completed successfully, and all measured requests
were successful with no HTTP 429 rejections. Goodput stayed close to offered
load at both rates, so this experiment does not establish a throughput
saturation point or a throughput gain from additional workers. p50 remained
nearly flat; p95 was lower at higher worker counts in these runs, while p99
changed less and remains affected by polling and run-to-run variability. This
is evidence of a latency effect in this workload, not proof that the worker
pool accelerated ONNX execution.

An exploratory 20,000 requests/s run was not included in the aggregate. The
1- and 2-worker runs completed, but the 4-worker condition had 227 client
connection-reset failures in one repetition, and the 8-worker condition was
not run. That incomplete probe cannot support a worker-count comparison.

## Reproduction notes

Build with the Release preset, then start the server with each run's declared
worker count, port, model, and batch settings before invoking the experiment
runner with that `--run-name`. The runner records settings and provenance but
does not start or verify the server process. The aggregate summary contains
the eight complete configurations and is calculated using the repository's
normal CSV metric and nearest-rank percentile functions.
