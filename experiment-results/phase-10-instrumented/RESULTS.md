# Phase 10 Instrumented Rerun

## Purpose and method

This rerun repeats the Phase 10 delay, offered-load, and open-loop/closed-loop
conditions with per-request server timing and actual formed batch size. It
preserves the older Phase 10 artifacts. The server was started and stopped
serially for each configuration so different server instances did not compete
with one another.

All runs used the ONNX Runtime CPU backend and
`tests/data/identity_dynamic_batch_2.onnx`, maximum batch size 8, HTTP transport,
1,100 requests with 100 warmups and 1,000 measured requests, and three
repetitions per configuration. The delay comparison used 500 RPS open-loop
traffic and delays 0, 1, and 5 ms. The offered-load sweep used delay 0 and
100–3,000 RPS. The final comparison used delay 1 ms, 500 RPS open-loop and
one-outstanding-request closed-loop traffic.

The generator was built in Debug mode. Open-loop concurrency was four callbacks;
HTTP completion polling slept 10 ms between pending-result polls. These are
measurements of this local configuration, not portable capacity results.

All 39 runs completed successfully: 3 delay configurations, 8 offered rates,
and 2 open/closed configurations, each with three repetitions. Each run wrote
all request records, including warmups, to CSV with a metadata sidecar.

## Results

Values below are medians of the three run-level metrics. The throughput column
is generator-observed completed-request throughput, not a server-side counter.

### Delay comparison: 500 RPS open-loop

| Max delay | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Completed req/s | Formed requests by batch size across 3,000 measured successes |
|---:|---:|---:|---:|---:|---|
| 0 ms | 0.925 | 12.871 | 18.125 | 500.24 | 1: 2,995; 2: 2; 3: 3 |
| 1 ms | 469.489 | 834.879 | 867.478 | 347.92 | 1: 117; 2: 37; 3: 334; 4: 2,512 |
| 5 ms | 501.544 | 888.566 | 924.439 | 341.65 | 1: 4; 2: 4; 3: 15; 4: 2,977 |

No batch larger than four formed in these runs, despite the configured maximum
of eight. The 1 ms/5 ms configurations did produce real batches, predominantly
of size four.

For the 1 ms runs, pooled mean server intervals were 0.039 ms admission-queue
wait, 0.946 ms batch-formation wait, 0.062 ms dispatch-queue wait, and 0.077 ms
backend execution. The corresponding client-observed latency was hundreds of
milliseconds. This indicates that the large delay accumulated outside those
measured server stages.

### Offered-load sweep: delay 0

| Offered req/s | p50 latency (ms) | p95 latency (ms) | Completed req/s | Maximum formed batch |
|---:|---:|---:|---:|---:|
| 100 | 1.417 | 11.179 | 100.08 | 1 |
| 250 | 1.296 | 11.672 | 250.13 | 1 |
| 500 | 1.057 | 11.400 | 500.25 | 2 |
| 750 | 0.499 | 10.981 | 750.39 | 1 |
| 1,000 | 0.587 | 26.065 | 995.42 | 2 |
| 1,500 | 0.656 | 48.227 | 1,489.63 | 3 |
| 2,000 | 0.439 | 8.023 | 1,999.84 | 1 |
| 3,000 | 0.430 | 12.592 | 2,999.75 | 1 |

Throughput tracked the offered rate through 3,000 RPS in this run set. Tail
latency varied substantially between repetitions at some rates: for example,
the 1,000 RPS p95 run values were 14.1, 26.1, and 121.1 ms; at 3,000 RPS they
were 12.6, 103.4, and 0.7 ms. The data do not establish a stable saturation
point.

At 3,000 RPS, pooled mean server intervals were approximately 0.009 ms
admission-queue wait, 0.002 ms batch-formation wait, 0.014 ms dispatch-queue
wait, and 0.014 ms backend execution. This is a tiny identity workload, so
these measurements do not represent capacity for substantive models.

### Open-loop versus closed-loop: delay 1 ms

| Mode | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Completed req/s | Formed batch sizes |
|---|---:|---:|---:|---:|---|
| Open-loop, 500 RPS | 495.116 | 900.573 | 942.153 | 338.39 | 1: 185; 2: 96; 3: 489; 4: 2,230 |
| Closed-loop, one outstanding | 12.460 | 12.970 | 13.171 | 81.64 | 1: 3,000 |

For open-loop, the median of the three run-level p50 dispatch lags was
483.0 ms; corresponding p50 latency was 495.1 ms. The pooled mean server
intervals were 0.057 ms admission queue, 0.918 ms batch formation, 0.075 ms
dispatch queue, and 0.096 ms execution. For closed-loop, the server intervals
were 0.117, 1.127, 0.097, and 0.092 ms respectively.

## Interpretation and limits

These runs materially improve the diagnosis:

- The 1 ms and 5 ms delays formed batches, usually of four. Batch size eight
  did not occur. Four-way client concurrency is consistent with the observed
  batch-size ceiling, although this experiment alone does not prove it is the
  only cause.
- At 500 RPS with delay 1 ms, most of the roughly 495 ms median end-to-end
  latency coincides with client-side dispatch lag. Server admission-queue
  wait, dispatch-queue wait, and backend execution are each much smaller.
  The earlier interpretation of this as hundreds of milliseconds of server
  queueing was not supported.
- Closed-loop's roughly 82 req/s is completion-coupled and therefore not a
  server capacity result. Its approximately 12.5 ms latency is consistent
  with one request at a time plus 10 ms polling behavior.
- Delay-0 throughput tracked the offered rate to 3,000 RPS, but run-to-run
  latency variability and the lightweight model prevent a universal
  saturation claim.
- `dispatch_lag_ms` is calculated from `actual_send_ms`, but the executor
  records that timestamp immediately before calling the request callback.
  For HTTP runs this is callback dispatch start, before DNS/connect/send; it
  is not a packet or socket-send timestamp. It is still useful evidence of
  time spent waiting for a client worker, but should be named and interpreted
  as client dispatch lag.
- Server intervals are derived from monotonic timestamps and are returned
  with terminal results. They omit HTTP parsing/response work and client
  transport/polling. The 10 ms poll sleep remains unchanged.
- Debug build, one short local run matrix, three repetitions per condition,
  one small identity model, and no server CPU-utilization measurement limit
  the conclusions.

The rerun supports a narrow finding: for this setup, the 1 ms batching delay
formed batches of about four, but the large measured open-loop tail was
primarily generator-side dispatch delay, not server admission queue or model
execution. It does not show that InferServe can serve arbitrary workloads at
3,000 RPS or that batching improves model throughput.

## Artifacts

- `delay-0ms/`, `delay-1ms/`, `delay-5ms/`: per-request CSVs, metadata, and
  run summaries for the delay comparison.
- `offered-load/`: per-request CSVs, metadata, and run summary for the offered
  rate sweep.
- `open-vs-closed-delay-1ms/`: per-request CSVs, metadata, and run summary for
  the open/closed comparison.
