# Completion polling interval comparison

The local synthetic-server sweep compares fixed-rate HTTP runs at 100 scheduled
arrivals/second. Each interval has three repetitions of 320 arrivals including
20 warmup arrivals (300 measured), load-generator concurrency 16, one server
worker, maximum batch size 8, and maximum batch delay 25 ms. The synthetic
backend does not use ONNX Runtime, so ONNX thread settings do not apply. Results
are from this host and workload; they are not a server-capacity claim.

The table reports medians across the three repetitions. Latency is scheduled
arrival to client-observed completion. CPU is process CPU as a percentage of one
core. Polls and TCP connections are averages per dispatched request. All
intervals dispatched all 900 measured requests across repetitions, with zero
failures and zero undispatched arrivals.

| Poll interval | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Server CPU (%) | Client CPU (%) | Polls/request | TCP connections/request |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 ms | 20.28 | 30.83 | 31.06 | 18.35 | 32.92 | 15.61 | 16.61 |
| 5 ms | 23.10 | 34.71 | 35.45 | 9.31 | 16.19 | 5.00 | 6.00 |
| 10 ms | 22.09 | 33.09 | 33.69 | 6.22 | 10.77 | 3.00 | 4.00 |
| 25 ms | 27.09 | 52.73 | 53.03 | 6.17 | 10.54 | 2.33 | 3.33 |
| 50 ms | 51.74 | 52.40 | 52.64 | 5.52 | 9.44 | 2.00 | 3.00 |

The 1 ms setting slightly reduced median latency versus 10 ms in this run, but
it more than doubled p95 server CPU and tripled polling traffic. The 25 and 50
ms settings reduced polling and CPU further while increasing observed latency,
especially at p50 for 50 ms. Keep 10 ms as the default: it is a middle point in
this measured tradeoff. This is an evaluation, not evidence that another
interval is universally better.

`summary.json` contains the per-run records and aggregate comparison. Each run
directory contains the request CSV and its metadata, load-generator output, and
server log. Reproduce with:

```sh
python3 scripts/compare_poll_intervals.py
```
