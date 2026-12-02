# Release Rerun with Decoupled Open-Loop HTTP Submission

## Purpose and method

This rerun checks whether separating HTTP admission submission from terminal
completion polling removes the generator-side dispatch backlog seen in the
earlier Release run. It uses ONNX Runtime CPU with
`tests/data/identity_dynamic_batch_2.onnx`, maximum batch size 8, 1 ms maximum
batch delay, HTTP transport, 1,100 requests per run, 100 warmups, and 1,000
measured requests. Open-loop targets 500 requests/sec with 16 submission
workers and 16 completion-polling workers. Closed-loop retains one outstanding
request. Each condition ran three times; server instances were started and
stopped sequentially.

The Release binaries were built in `build/release-validation` with GCC 15.2.0
and C++20 on Linux. The host reported a 12th Gen Intel Core i5-1235U and 12
logical CPUs. The checked-in workload is
[`phase-10-release-1ms-open-vs-closed-decoupled.json`](../../experiments/phase-10-release-1ms-open-vs-closed-decoupled.json).
Run `scripts/run_experiment.py` once per condition with `--run-name`, starting
and stopping the corresponding server between conditions. The sidecars record
the declared server configuration, model and executable SHA-256 values, source
revision and dirty state, source-state fingerprint, experiment and effective
run configuration fingerprints, and load-generator executable hash. The
repository revision was `7142f6bda108484fdeb63caea649a914d0073931`; the tree
was dirty. The source-state SHA-256 was
`bb7739b5e97ba7de63fbc3fa6dcd46abfda4fda737aa4c7828a432340572a2f5`.
The model SHA-256 was
`80223003d94fd150e521a10383ed582a2e290e4991e315dbde100a702ee60b47`;
the server executable SHA-256 was
`586685021f10d2f00d8a18252ff35d3448069cee3795eb8a27b1dc03acbcc909`.
The runner records the server settings as declared provenance; it does not
independently verify which process is listening.

To reproduce the sequential lifecycle, start the configured server on the
listed port, then run that workload:

```sh
build/release-validation/inferserve 18400 --backend onnx \
  --model tests/data/identity_dynamic_batch_2.onnx \
  --max-batch-size 8 --max-batch-delay-ms 1
python3 scripts/run_experiment.py \
  experiments/phase-10-release-1ms-open-vs-closed-decoupled.json \
  --run-name open-loop-500-rps-delay-1ms-concurrency-16
# Stop the first server, then start port 18401 with the same model and options.
python3 scripts/run_experiment.py \
  experiments/phase-10-release-1ms-open-vs-closed-decoupled.json \
  --run-name closed-loop-delay-1ms
```

## Results

Values are medians of the three run-level metrics; parentheses show the
minimum and maximum of those run-level values. Latency percentiles use the
runner's nearest-rank calculation. Throughput is the generator-observed
completed-request estimate, not a server-side counter.

| Workload | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Throughput (req/s) | Median dispatch lag (ms), run range |
|---|---:|---:|---:|---:|---:|
| Open-loop, 500 RPS, concurrency 16 | 10.997 (10.983–11.039) | 12.533 (12.350–12.626) | 15.002 (14.625–15.127) | 497.727 (497.639–497.932) | 0.114 (0.110–0.118) |
| Closed-loop | 11.616 (11.394–11.913) | 12.539 (12.485–12.578) | 14.254 (13.865–14.925) | 86.551 (84.264–87.497) | 0 |

All six runs completed with 1,000 successful measured requests and no measured
failures. Across the 3,000 measured open-loop requests, actual batch sizes
were: 1: 2,845; 2: 114; 3: 33; 4: 8. All 3,000 measured closed-loop requests formed
singleton batches.

Pooled mean server-stage intervals were:

| Workload | Admission queue (ms) | Batch formation (ms) | Dispatch queue (ms) | Backend execution (ms) |
|---|---:|---:|---:|---:|
| Open-loop | 0.042 | 1.089 | 0.050 | 0.042 |
| Closed-loop | 0.086 | 1.117 | 0.085 | 0.073 |

## Interpretation and limitations

Compared with the earlier Release run using four blocking HTTP callbacks,
decoupled submission at concurrency 16 reduced median dispatch lag from
415–531 ms to 0.110–0.118 ms and allowed this run to track the 500 requests/sec
target. This supports the finding that the earlier approximately 346
requests/sec result was limited by that load-generator configuration; it was
not evidence of server saturation.

The new run does **not** show a batching benefit under this condition. Nearly
all measured open-loop requests formed batches of size one, despite a maximum
batch size of eight and a 1 ms delay. The configured delay is not a guarantee
that a multi-request batch will form; the observed arrival spacing and
scheduling determine batch composition.

Client-observed latency remains around 11 ms because it includes HTTP
completion polling at 10 ms intervals and detection delay. Server-stage
measurements remain far below this end-to-end value. The comparison confirms
the mechanism for this local workload only. It does not establish a general
capacity limit, a universal delay/batch-size relationship, or a batching
speedup. Results should not be extrapolated to other models or hosts.
