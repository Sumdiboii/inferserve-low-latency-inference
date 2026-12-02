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
This rerun was performed from a separate clean checkout at source revision
`18f1b4583dc5bd353c498fd1f2859f22151dcd44`. The source tree was clean for all
six runs; the recorded source-state SHA-256 is
`e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855`
(the SHA-256 of an empty diff). The sidecars record the declared server
configuration, model and executable SHA-256 values, source revision and dirty
state, experiment and effective run configuration fingerprints, and
load-generator executable hash.
The model SHA-256 was
`80223003d94fd150e521a10383ed582a2e290e4991e315dbde100a702ee60b47`;
the server executable SHA-256 was
`586685021f10d2f00d8a18252ff35d3448069cee3795eb8a27b1dc03acbcc909`.
The runner records the server settings as declared provenance; it does not
independently verify which process is listening.

To reproduce the sequential lifecycle, start the configured server on the
listed port, then run that workload. Keep runner output outside the checkout so
the second condition also records a clean source tree:

```sh
RESULTS_DIR=/tmp/inferserve-phase-10-release-rerun
build/release-validation/inferserve 18400 --backend onnx \
  --model tests/data/identity_dynamic_batch_2.onnx \
  --max-batch-size 8 --max-batch-delay-ms 1
python3 scripts/run_experiment.py \
  experiments/phase-10-release-1ms-open-vs-closed-decoupled.json \
  --run-name open-loop-500-rps-delay-1ms-concurrency-16 \
  --output-dir "$RESULTS_DIR"
# Stop the first server, then start port 18401 with the same model and options.
python3 scripts/run_experiment.py \
  experiments/phase-10-release-1ms-open-vs-closed-decoupled.json \
  --run-name closed-loop-delay-1ms \
  --output-dir "$RESULTS_DIR"
```

The saved artifacts in this report were generated that way from a clean
detached checkout of the recorded revision; the Release build directory was
reused and matched the recorded server and load-generator binary hashes.

## Results

Values are medians of the three run-level metrics; parentheses show the
minimum and maximum of those run-level values. Latency percentiles use the
runner's nearest-rank calculation. Throughput is the generator-observed
completed-request estimate, not a server-side counter.

| Workload | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Throughput (req/s) | Median dispatch lag (ms), run range |
|---|---:|---:|---:|---:|---:|
| Open-loop, 500 RPS, concurrency 16 | 10.843 (10.754–10.926) | 13.623 (13.427–13.976) | 15.626 (15.381–16.115) | 497.817 (497.569–497.873) | 0.092 (0.080–0.116) |
| Closed-loop | 11.184 (11.064–11.512) | 12.973 (12.476–13.560) | 14.955 (14.540–15.020) | 88.506 (86.281–89.585) | 0 |

All six runs completed with 1,000 successful measured requests and no measured
failures. Across the 3,000 measured open-loop requests, actual batch sizes
were: 1: 2,646; 2: 238; 3: 99; 4: 12; 5: 5. All 3,000 measured closed-loop requests formed
singleton batches.

Pooled mean server-stage intervals were:

| Workload | Admission queue (ms) | Batch formation (ms) | Dispatch queue (ms) | Backend execution (ms) |
|---|---:|---:|---:|---:|
| Open-loop | 0.052 | 1.075 | 0.055 | 0.043 |
| Closed-loop | 0.076 | 1.140 | 0.086 | 0.062 |

## Interpretation and limitations

Compared with the earlier Release run using four blocking HTTP callbacks,
decoupled submission at concurrency 16 reduced median dispatch lag from
415–531 ms to 0.080–0.116 ms and allowed this run to track the 500 requests/sec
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
