# Phase D: Real-model batching comparison

## Method

This paired comparison tested a size-one server against bounded batches on
the same non-Identity MLP used by the Phase D baseline. The conditions were
maximum batch size 1 with 0 ms delay, and maximum batch size 8 with a 5 ms
formation delay. The workload was fixed-rate open-loop HTTP at 2,000 scheduled
arrivals/sec, 1,100 total requests per run (100 warmup and 1,000 measured),
16 client workers, a 1 ms completion poll, one server worker, and 128 float
inputs. Five repetitions were fixed in advance, with condition order
randomized within each pair using seed 20261208.

Both used Release builds, ONNX Runtime CPU 1.20.1, ONNX intra-op and inter-op
threads 1/1, and sequential graph execution. The frozen model
`tests/data/mlp_dynamic_batch_128x256x128.onnx` has SHA-256
`76704be8c21aea2e5a9f8a9595dfa49d8cc6d4e960187ff4f01f7558bcfcf8c5`.
Server and client shared the 12th Gen Intel Core i5-1235U host with 12 logical
CPUs, running Linux kernel `7.0.0-38-generic`; the client was not CPU-pinned.
Per-run metadata records OS, compiler, CPU/load, polling, executable hashes,
request outcomes, and server-stage timings.

## Results

All 10 runs completed with 1,000 successful measured requests and zero
failures or undispatched arrivals. The size-eight condition formed full
size-eight batches for 4,952 of 5,000 measured requests (99.04%); remaining
requests were in partial batches.

| Median across five runs | Size 1, delay 0 ms | Size 8, delay 5 ms |
| --- | ---: | ---: |
| Client-observed p50 | 0.296 ms (0.284–0.303) | 2.557 ms (2.513–2.616) |
| Client-observed p95 | 1.903 ms (1.345–3.549) | 4.831 ms (4.772–6.391) |
| Client-observed p99 | 4.676 ms (3.014–6.815) | 6.250 ms (5.153–8.668) |
| Successful goodput | 2,000.004 req/s (1,995.634–2,000.570) | 1,988.115 req/s (1,969.797–1,996.175) |
| Server CPU (% of one core) | 35.97% | 39.43% |
| Client CPU (% of one core) | 51.13% | 71.93% |
| Mean queue wait | 0.037 ms | 0.021 ms |
| Mean batch wait | 0.002 ms | 1.741 ms |
| Mean dispatch wait | 0.041 ms | 0.020 ms |
| Mean backend execution | 0.032 ms | 0.095 ms |

The paired median p50 increased by 2.261 ms, p95 by 3.027 ms, and p99 by
1.784 ms in the batched condition; all five paired differences were positive
for each percentile. Median goodput fell by about 0.6%. The run-level ranges
are descriptive, not confidence intervals.

This confirms the batching path works on a real model and reliably forms
large batches under this offered workload. It did not improve latency or
goodput for this small MLP: formation wait outweighed the reduced queue and
dispatch wait, and client/server CPU use was higher. Keep batching configurable
and do not claim a performance gain for this model and workload. A larger,
more compute-intensive model may have a different tradeoff.

## Reproduction and artifacts

The paired runner randomizes condition order and writes a JSON summary, raw
request CSVs, metadata sidecars, server logs, and captured generator output.
Run from the repository root:

```sh
python3 scripts/compare_batching.py \
  --conditions 1:0,8:5 --requests 1100 --warmup 100 --rate 2000 \
  --repetitions 5 --concurrency 16 --server-workers 1 \
  --poll-interval-ms 1 --input-size 128 --build-type Release \
  --output-dir experiment-results/phase-d-batching
```
