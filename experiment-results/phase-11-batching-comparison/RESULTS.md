# Phase 11: Controlled Batching Comparison

## Purpose and method

This experiment checks that a multi-request batch can form under the current
HTTP load generator, then compares it with a size-one server under the same
offered workload. Both conditions used ONNX Runtime CPU with
`tests/data/identity_dynamic_batch_2.onnx`, fixed-rate open-loop HTTP traffic
targeting 2,000 requests/sec, 1,100 total requests (100 warmups and 1,000
measured requests), load-generator concurrency 16, and three repetitions.
The disabled condition used maximum batch size 1 and zero delay. The enabled
condition used maximum batch size 8 and a 5 ms maximum formation delay. These
server batching settings were the only intended condition changes.

The Release server and load generator were built with GCC 15.2.0 and C++20 on
Linux x86_64. The host was a 12th Gen Intel Core i5-1235U with 12 logical CPUs.
The client completion-poll interval was 10 ms. Conditions were started and
stopped sequentially, with batching disabled first; they were not randomized
or interleaved. The server was started with the settings listed in the
configuration and its `/health` endpoint returned HTTP 200 before each run.
The runner records server settings as declared provenance and does not
independently verify the listening process.

All six runs completed with 1,000 successful measured requests and no measured
failures. Source provenance recorded the clean source revision
`48a5e0493a631e88d44169ecd5d738273a9a1074` for both conditions. The metadata
sidecars contain the model, server executable, and load-generator SHA-256
hashes, effective configuration fingerprints, timestamps, and host details.
The checked-in workload definitions are
[`phase-11-batching-disabled.json`](../../experiments/phase-11-batching-disabled.json)
and
[`phase-11-batching-enabled.json`](../../experiments/phase-11-batching-enabled.json).
Raw request CSVs, sidecars, and runner summaries are in the `disabled/` and
`enabled/` subdirectories.

## Results

The table gives medians of the three run-level metrics; ranges show the
minimum and maximum run-level values. Latency is client-observed
scheduled-arrival-to-completion latency, including the HTTP completion-polling
detection delay. Goodput is the generator-side successful goodput per measured
outcome window, not a server-side counter.

| Condition | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Successful goodput (req/s) |
|---|---:|---:|---:|---:|
| Batching disabled (max size 1) | 0.362 (0.293–0.455) | 0.549 (0.523–0.625) | 10.561 (0.737–10.585) | 2,000.48 (1,998.73–2,000.64) |
| Batching enabled (max size 8, 5 ms) | 10.671 (10.651–10.694) | 11.643 (11.623–11.791) | 12.038 (12.015–12.104) | 1,959.64 (1,959.14–1,959.89) |

Actual batch sizes are counted per measured request, pooled across the three
repetitions:

| Condition | Requests by actual batch size |
|---|---|
| Batching disabled | 1: 3,000 |
| Batching enabled | 4: 12; 8: 2,988 |

Thus 99.6% of measured requests in the enabled condition belonged to a
maximum-size batch. All measured requests succeeded in both conditions.

Pooled mean server-stage intervals across the 3,000 measured request records
per condition were:

| Condition | Admission queue (ms) | Batch formation (ms) | Dispatch queue (ms) | Backend execution (ms) |
|---|---:|---:|---:|---:|
| Batching disabled | 0.013 | 0.002 | 0.016 | 0.015 |
| Batching enabled | 0.014 | 1.758 | 0.019 | 0.035 |

## Interpretation and limitations

This workload reliably formed batches, unlike the earlier 500 requests/sec
run where almost all requests were singletons. It provides concrete evidence
that the batching path is exercised and its configured maximum can be reached.

This comparison does **not** show a latency or throughput benefit from
batching for this identity-model workload. With batching enabled, measured
goodput was about 2% lower, and client-observed p50/p95 latency was higher.
The enabled requests spent an average of about 1.76 ms in batch formation;
backend execution remained small in both conditions. The 10 ms polling
interval is also visible in client latency, so the end-to-end difference
should not be attributed solely to batch formation. The p99 spread in the
disabled runs also shows polling-related variability.

These are three sequential local repetitions per condition, not a randomized
or interleaved study. The identity model is useful for examining serving
mechanics but does not represent substantive model computation. The result
does not establish general batching performance, server capacity, or behavior
on other models or hosts.

## Reproduction

Use a clean checkout containing these experiment configurations, plus the
Release binaries and model identified in the metadata. Run each server in one
terminal and the runner in another. Keep output outside the checkout so
provenance remains clean. After the first three repetitions finish, stop that
server before starting the second:

Start the disabled server in one terminal:

```sh
build/release-validation/inferserve 18410 --backend onnx \
  --model tests/data/identity_dynamic_batch_2.onnx \
  --max-batch-size 1 --max-batch-delay-ms 0
```

In another terminal, run its three repetitions:

```sh
python3 scripts/run_experiment.py experiments/phase-11-batching-disabled.json \
  --load-generator build/release-validation/inferserve_load_generator \
  --output-dir /tmp/inferserve-phase11-reproduction/disabled
```

Stop the first server, then start the enabled server in the first terminal:

```sh
build/release-validation/inferserve 18411 --backend onnx \
  --model tests/data/identity_dynamic_batch_2.onnx \
  --max-batch-size 8 --max-batch-delay-ms 5
```

Run its three repetitions in the second terminal:

```sh
python3 scripts/run_experiment.py experiments/phase-11-batching-enabled.json \
  --load-generator build/release-validation/inferserve_load_generator \
  --output-dir /tmp/inferserve-phase11-reproduction/enabled
```
