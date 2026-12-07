# Phase C.1 — independent load-generator calibration

## Method

The Release load-generator executable was run against a minimal local HTTP
endpoint implemented by
[`calibrate_load_generator.py`](../../scripts/calibrate_load_generator.py).
The endpoint accepts each `POST /infer` immediately with HTTP 202 and returns
an immediate terminal-success response to `GET /results/{id}`. It performs no
model inference and has no InferServe admission, batching, or worker queues.
The endpoint uses `ThreadingHTTPServer` with a 1,024-connection listen
backlog. Each HTTP exchange closes its TCP connection, matching the client's
current transport behavior.

Each profile ran 2,100 requests: 100 warmups and 2,000 measured arrivals,
with three repetitions and load-generator concurrency 32. The target rates
were 250, 500, 1,000, 2,000, and 4,000 requests/s. The loopback endpoint
counts inference submissions, completion polls, unexpected requests, and
response-write failures. The harness records each load-generator process's
user and system CPU time, per-request CSV metrics, and its own process CPU
time while serving the endpoint.

Host: 12th Gen Intel Core i5-1235U, Linux x86-64, kernel `7.0.0-38-generic`,
12 logical CPUs. The
load-generator executable SHA-256 and source revision are recorded in
[`summary.json`](./summary.json). Per-run CSVs, metadata sidecars, and captured
stdout/stderr are retained in this directory.

## Results

Values are medians across the three repetitions. CPU values are percentages
of one logical CPU. “Completed / undispatched” is measured-request count;
the endpoint counters include warmups.

| Target (req/s) | Completed / undispatched | Generator CPU | Endpoint harness CPU | Callback dispatch lag p95 (ms) | Client latency p50 / p95 (ms) | Interpretation |
| ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 250 | 2,000 / 0 in all runs | 13.7% | 45.2% | 0.316 | 2.29 / 3.17 | Schedule maintained; no failures. |
| 500 | 2,000 / 0 in all runs | 19.5% | 60.5% | 0.244 | 1.53 / 2.17 | Schedule maintained; no failures. |
| 1,000 | 2,000 / 0 in all runs | 27.3% | 87.3% | 0.152 | 0.92 / 4.30 | All requests completed; endpoint harness approached one core. |
| 2,000 | 2,000 / 0 in all runs | 33.4% | 132.0% | 186.032 | 86.30 / 242.26 | All completed, but callback starts fell far behind schedule and endpoint CPU exceeded one core. |
| 4,000 | 1,711 / 289 median | 30.0% | 131.5% | 703.556 | 489.13 / 757.35 | Pending-request queue filled; the combined endpoint/client path did not maintain the schedule. |

At 250, 500, and 1,000 requests/s, all three repetitions recorded 2,000
successful measured requests, zero failures, zero undispatched requests, and
exactly 2,100 endpoint submissions and polls per repetition. At 2,000, all
requests eventually completed, but callback dispatch lag showed the generator
was no longer presenting arrivals on schedule. At 4,000, the bounded pending
request queue left a median 289 measured arrivals undispatched.

The 2,000 and 4,000 profiles also drove the Python endpoint harness above one
logical CPU. These higher-rate results therefore characterize the combined
load-generator, loopback, and threaded-endpoint path; they do not isolate a
load-generator ceiling. Even at 1,000 requests/s, endpoint CPU was near one
core. This calibration establishes a clean local baseline through 500
requests/s and a successful but endpoint-limited run at 1,000 requests/s. It
does not establish InferServe capacity or the load generator's maximum rate.

## Reproduction

Build the Release load generator, then run from the repository root:

```sh
python3 scripts/calibrate_load_generator.py \
  --load-generator build/release/inferserve_load_generator \
  --rates 250,500,1000,2000,4000 \
  --requests 2100 --warmup 100 --repetitions 3 --concurrency 32 \
  --output-dir experiment-results/phase-c-load-generator-baseline
```

The command writes a machine-readable aggregate summary and preserves every
run's CSV, metadata sidecar, and process output. A nonzero exit status means at
least one profile returned a load-generator error or undispatched requests;
the summary is still written so those outcomes remain inspectable.
