# Phase D: Real-model worker scaling

## Method

This paired experiment compared one, two, and four server workers while
holding the real MLP, batch policy, ONNX thread settings, and workload fixed.
The model was `tests/data/mlp_dynamic_batch_128x256x128.onnx`, SHA-256
`76704be8c21aea2e5a9f8a9595dfa49d8cc6d4e960187ff4f01f7558bcfcf8c5`. Each
condition used Release, ONNX Runtime CPU 1.20.1, intra-op/inter-op threads
1/1, sequential graph execution, batch size 1 with no delay, and 128 float
inputs. The open-loop workload targeted 2,000 arrivals/sec, with 1,100 total
requests per run (100 warmup, 1,000 measured), 16 client workers, and 1 ms
completion polling.

Five repetitions were set before collection. Worker-count order was randomized
within each repetition using seed 20261208. The server and client shared the
12th Gen Intel Core i5-1235U host with 12 logical CPUs; the client was not
CPU-pinned. Sidecars record host, compiler, build, source, model, and
load-generator metadata. The ONNX backend serializes access to its shared
session with a mutex, so extra server workers cannot call `Run()` concurrently.

## Results

All 15 runs completed 1,000 measured requests, with zero failures and zero
undispatched arrivals. Every measured batch had size one.

| Median across five runs | 1 worker | 2 workers | 4 workers |
| --- | ---: | ---: | ---: |
| Client-observed p50 | 0.302 ms | 0.313 ms | 0.317 ms |
| Client-observed p95 | 2.323 ms | 1.872 ms | 1.991 ms |
| Client-observed p99 | 6.209 ms | 4.842 ms | 4.460 ms |
| Successful goodput | 2,000.229 req/s | 1,999.742 req/s | 1,995.715 req/s |
| Server CPU (% of one core) | 35.98% | 33.78% | 35.56% |
| Client CPU (% of one core) | 50.72% | 47.27% | 50.14% |
| Mean backend execution/request | 0.034 ms | 0.041 ms | 0.041 ms |

Paired changes versus one worker were not consistent across repetitions.
For two workers, median p95 changed by -0.888 ms (paired range -1.533 to
+0.499 ms) and p99 by -1.423 ms (range -4.062 to +0.397 ms). For four workers,
p95 changed by -0.332 ms (range -1.901 to +0.589 ms) and p99 by -1.699 ms
(range -2.945 to +1.724 ms). These observed ranges are not confidence
intervals. Median goodput changed by -0.303 req/s with two workers and
-4.924 req/s with four workers.

This workload shows no worker-scaling throughput gain. The tail-latency
medians for two and four workers were lower, but paired differences crossed
zero and p50 did not improve; the data is not strong enough to call those
changes a repeatable gain. Keep one worker for this shared-session MLP setup.
The result does not generalize to a backend that supports concurrent session
execution or a heavier model.

## Reproduction and artifacts

The paired runner randomizes worker-count order and writes a JSON summary,
request CSVs, metadata sidecars, server logs, and captured generator output.
Run from the repository root:

```sh
python3 scripts/compare_worker_counts.py \
  --worker-counts 1,2,4 --requests 1100 --warmup 100 --rate 2000 \
  --repetitions 5 --concurrency 16 --poll-interval-ms 1 \
  --input-size 128 --build-type Release \
  --output-dir experiment-results/phase-d-worker-scaling
```
