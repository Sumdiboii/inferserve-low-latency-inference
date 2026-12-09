# Benchmark plots

Create two SVG plots from per-request load-generator CSV files:

```sh
python3 scripts/plot_benchmark_results.py \
  --synthetic synthetic.csv \
  --onnx onnx-runtime-cpu.csv \
  --output-dir plots
```

When `--csv results.csv` is supplied to the load generator, it also writes
`results.csv.metadata.json` with the run configuration and available local
build/runtime information. It includes pattern, open/closed-loop mode, transport,
request count, warmup count, input vector length, actual execution duration,
scheduled duration (open-loop), target rate and Poisson seed where applicable, load-generator concurrency limit,
completion polling sleep interval for HTTP runs, HTTP destination,
UTC start time, compiler, C++ standard, and OS. When run through
`scripts/run_experiment.py` with a `server` configuration, `backend_identity`
and `server_configuration` record the declared backend, model and SHA-256,
server executable and SHA-256, build type when declared, maximum batch size,
and maximum batch delay.
Experiment run entries can set `poll_interval_ms` (1–60,000); the runner passes
it to the load generator and the generated metadata records the effective
polling interval.
The server configuration also records the inference worker count (default 1).
For ONNX runs it records the currently fixed session settings: intra-op and
inter-op thread counts of 1 and sequential execution mode.
The runner does not launch or verify the listening server process, so these
settings are declared provenance, not runtime attestation. Missing server
configuration produces a warning and leaves the fields null. Direct
load-generator runs also leave them null. Null rate, seed, concurrency, or
destination values mean not applicable or not configured for that run. For
open-loop HTTP runs, the concurrency value is the worker count used
independently by both the admission-submission and completion-polling pools;
the default is four. Closed-loop runs have one outstanding request. Open-loop
concurrency is configurable from 1 to 64 by the load-generator CLI or the
experiment-runner `concurrency` field.
The metadata also reports the effective worker count and upper bounds for
outstanding admitted inferences, simultaneous HTTP exchanges, and total
generator work. For open-loop HTTP, with `W = min(concurrency, request_count)`,
these are respectively `min(request_count, 1,024 + 2W)`,
`min(request_count, 2W)`, and `min(request_count, 2,048 + 2W)`. The two queue
capacities are each 1,024. Simulated open-loop work is bounded by
`min(request_count, 1,024 + W)`, and closed-loop work by one request. These
limits describe the client executor; server rejection or failure can reduce
accepted/completed work.
The sidecar also records open-loop request and completion queue capacities,
process user and system CPU seconds, and client CPU as a percentage of one core.
The CSV preserves the historical `actual_send_ms` column and adds
`callback_start_ms` (the callback start represented by that legacy column),
`socket_send_ms` (immediately before the first POST `send()` syscall),
`http_acknowledged`, and per-request request/completion queue saturation flags.
Each request row also includes `polling_request_count` (GET requests fully sent
to `/results/{id}`) and `tcp_connection_count` (successfully established TCP
connections for the admission POST and completion polls). Run summaries show
both totals and their averages per HTTP 202 admission. A failed connection is
not counted as established; a poll whose GET could not be fully sent is not
counted as a polling request.
The socket timestamp is a client send attempt; it does not prove server receipt.
Run summaries report scheduled arrivals, callback starts, POST send attempts,
HTTP 202 admissions, failures, undispatched arrivals, and queue saturation.
The sidecar also records CPU architecture and model, logical CPU count, process
CPU affinity, kernel version, system load at the start and end of the run,
and cgroup CPU quota/period/limit where available on Linux. Affinity applies only
to the load generator process. CPU and load fields are `null` when collection is
not reliable; no CPU pinning or load-based rejection is performed.

The experiment runner adds the Git `source_revision`, whether the repository
tree was dirty, a SHA-256 fingerprint of the tracked diff plus included
untracked project files, hashes for the experiment and effective run
configuration, and the load-generator executable hash. Build/source hashes
identify the state used to produce the artifact but do not by themselves make a
dirty tree reconstructable; preserve the corresponding source changes as well.

Experiment summaries use separate names for client- and server-side timing.
Each run's `client_observed_latency_ms` contains p50/p95/p99 measured from
scheduled arrival until the client observes completion. It includes client
dispatch delay, HTTP exchanges, and completion-poll detection. The separate
`server_stage_timings_ms` field summarizes queue wait, batch wait, dispatch
wait, and execution values reported by the server in the request CSV. CSV
values are nanoseconds; summary values are milliseconds. Do not add server
stage durations to the client latency or describe them as client latency.
Configuration aggregates retain the same distinction with
`client_observed_latency_ms` and `server_stage_mean_ms_across_runs`.
Each run entry also embeds a `provenance` object next to its measurements. It
contains the declared run configuration, resolved server/model configuration,
source revision and dirty-tree fingerprint, and hashes for the experiment,
effective run configuration, and load-generator executable. Its
`load_generator_metadata` member contains environment details such as the
compiler, OS, CPU, and runtime settings. The sidecar path remains available in
`metadata`; if no valid sidecar was produced, embedded load-generator metadata
is null while declared configuration and source provenance remain present.
The runner verifies that every non-empty CSV request row is accounted for by
the configured `count`, and that marked warmup rows match `warmup_count`; a
mismatch marks the run failed. Run and aggregate summaries report request,
warmup, measured, and batch-size-observation counts. For each successful run,
the batch histogram sum must equal the batch-size-observation count, which may
be lower than measured request rows when the server did not report batch size.
Configuration and top-level row totals include valid artifacts from successful
runs and retain failed request rows that appear in those CSVs.
Failed attempts remain in each configuration's run list with exit code,
failure detail, artifact paths, and per-artifact availability flags. A
configuration is complete only when all three repetitions succeed; its
successful and failed run counts are both explicit. Aggregate performance
metrics use successful runs only. Partial CSV or metadata files produced by a
failed attempt remain available at the reported paths and do not turn the run
into a success.

The script uses only the Python standard library. It writes `latency_percentiles.svg`
(p50, p95, and p99 scheduled-arrival-to-completion latency in milliseconds) and
`throughput.svg` (successful measured requests per measured outcome-window
second). The
input labels are supplied by the two command-line options; the CSV format itself
does not record the backend type. Use files captured from the matching backend
runs. The script cannot verify backend identity or whether a file is a smoke run;
smoke-test plots are useful for checking the workflow, not as benchmark evidence.
Same-time burst inputs and single-request inputs show throughput as `n/a`, since
they do not define a sustained arrival window. The throughput plot describes
generator-side request completion; an HTTP 202 response means admission, not
inference completion. Legacy CSV files without the `error` column are rejected
because they cannot identify requests that were not dispatched.
CSV files containing a `warmup` column exclude rows marked `true` from latency
and throughput calculations. Legacy CSV files without the `warmup` column are
treated as fully measured runs.
The HTTP load generator opens a TCP connection for each HTTP exchange and closes
it afterward. In particular, this includes the `/infer` admission request and
each `/results/{request_id}` polling request. Thus, reported HTTP request latency
includes connection establishment and teardown effects, as well as
completion-polling detection delay; it is client-observed end-to-end latency,
not pure inference execution latency.

HTTP completion polling defaults to 10 ms and can be changed per run with
`--poll-interval-ms <N>` (positive milliseconds, up to 60,000). The setting is
recorded in the load-generator metadata. To compare intervals against the local
synthetic backend, build the Release server and load generator, then run
`python3 scripts/compare_poll_intervals.py`. To compare with a real ONNX model,
pass `--backend onnx --model <path> --input-size <N>`. The script repeats the
same fixed arrival schedule at each requested interval, randomizes condition
order within each repetition, and records client-observed
scheduled-to-completion latency, dispatch lag, failures, undispatched requests,
polls and TCP connections per admitted request, server process CPU, and server
pipeline-stage totals. Its `summary.json` includes per-run data, medians by
interval, paired latency differences for 1 ms versus 10 ms when both are
included, and observed difference ranges (not confidence intervals). Compare
latency and CPU/request overhead together. The real-MLP 1 ms versus 10 ms
comparison and raw results are recorded in
[`../experiment-results/phase-d-poll-interval/RESULTS.md`](../experiment-results/phase-d-poll-interval/RESULTS.md).

For a paired real-model batching comparison, run
`python3 scripts/compare_batching.py --conditions 1:0,8:5` with Release server
and load-generator binaries. Each `size:delay` condition uses the same model,
arrival rate, polling interval, worker count, and client concurrency; condition
order is randomized within repetitions. The generated summary reports actual
batch-size histograms, p50/p95/p99, goodput, server/client CPU, and mean server
stage times. See the checked-in MLP result at
[`../experiment-results/phase-d-batching/RESULTS.md`](../experiment-results/phase-d-batching/RESULTS.md).

Worker scaling can be compared with
`python3 scripts/compare_worker_counts.py --worker-counts 1,2,4`. The runner
holds the MLP, batch-size-one policy, ONNX threads, workload, polling interval,
and client concurrency fixed, and randomizes worker-count order within each
pair. Its summary includes latency and goodput differences, client/server CPU,
stage timings, failures, and batch histograms. See the measured comparison at
[`../experiment-results/phase-d-worker-scaling/RESULTS.md`](../experiment-results/phase-d-worker-scaling/RESULTS.md).

The current close-per-request HTTP transport established about 2.1 TCP
connections per inference in the real-MLP polling runs. Persistent connections
were assessed but not benchmarked: the current server would keep one of its
four HTTP workers occupied while a persistent client waits between polls.
The measured baseline and the reason to defer a keep-alive comparison are in
[`../experiment-results/phase-d-connection-reuse/RESULTS.md`](../experiment-results/phase-d-connection-reuse/RESULTS.md).

The `inferserve_onnx_stage_profile` target profiles the real ONNX backend
without HTTP. It reports input packing, ONNX Runtime call, output validation
and scattering, and total backend-call timings, and writes every measured
sample to CSV. Run it with a model path, input size, warmup count, measurement
count, and output CSV path. The five-run MLP profile and allocation-count
limitations are recorded in
[`../experiment-results/phase-d-backend-profile/RESULTS.md`](../experiment-results/phase-d-backend-profile/RESULTS.md).

The `inferserve_completion_registry_profile` target measures the production
`CompletionRegistry::record_pending` method with 0, 256, 1,024, and 4,096
unexpired terminal records. It emits per-call samples and randomizes condition
order across repetitions. Its measured scaling and reproduction command are
in [`../experiment-results/phase-d-registry-profile/RESULTS.md`](../experiment-results/phase-d-registry-profile/RESULTS.md).

## Metric interpretation

The JSON experiment runner also writes a batch-size histogram and server-stage
timing summary for each run. The histogram counts measured request rows by the
server-reported actual batch size; it is request-weighted, not a count of batch
events, and excludes warmup rows or rows without a batch-size observation.
For each available server stage (`queue_wait`, `batch_wait`, `dispatch_wait`,
and `execution`), the per-run summary reports mean, median, p50, p95, minimum,
maximum, and sample count. CSV nanoseconds are converted to milliseconds.

The configuration-level histogram sums request counts across successful runs.
Its stage summary reports the median, minimum, and maximum of each successful
run's stage mean, plus the number of runs contributing a value; it does not
pool the individual timing samples across runs. These are server-reported
intervals and remain distinct from the existing client-observed latency
percentiles. Older CSVs without the stage or batch-size columns produce empty
histograms or `null` stage summaries rather than fabricated measurements.

The latency plot uses scheduled-arrival-to-client-observed-completion for
successful dispatched measured requests. Server execution and pipeline
intervals are available in the added CSV fields but are not what the latency
plot summarizes. Successful goodput is the number of successful dispatched
measured requests divided by the interval from the first measured scheduled
arrival (or generator start when warmup is disabled) through the latest
measured request-record timestamp. Failed requests contribute their recorded
completion time; undispatched requests contribute their dispatch-attempt
time. It is undefined for a single measured arrival or a same-time burst.
Warmup rows are excluded from both calculations. Failure,
HTTP rejection, terminal failure, and undispatched requests are retained in the
CSV and should be reported separately rather than counted as successful
throughput. If a completion record was evicted before polling, the request
remains a failed dispatched row with `completion_result_missing=true`; it is
not counted as a terminal inference failure or an HTTP admission rejection.
The same condition can occur after a server restart clears its in-memory
completion registry.

`dispatch_lag_ms` is callback start (`actual_send_ms`) minus scheduled arrival
time. `socket_send_ms` is the first POST send syscall attempt; its lag from the
scheduled arrival is reported separately and includes callback queueing, DNS,
and connect. Neither value proves server receipt or measures server queue
delay. Open-loop arrivals continue to be scheduled
independently of completions; closed-loop runs wait for one
completion before issuing the next request, so their effective rate changes as
latency changes. This is the coordinated-omission mechanism discussed in
[`ARCHITECTURE.md`](./ARCHITECTURE.md) and Phase 10.4, not a rate-matched
throughput comparison.

New CSVs include `server_batch_size`, `server_queue_wait_ns`,
`server_batch_wait_ns`, `server_dispatch_wait_ns`, and `server_execution_ns`.
These per-request fields separate server pipeline intervals from client-observed
end-to-end latency. The archived Phase 10 CSVs predate those fields and cannot
verify batch aggregation or isolate server time. Neither the old nor new
artifacts alone establish a causal saturation threshold; in particular, Phase
10.3's higher-rate latency variability should not be read as proof of a
throughput plateau.

### Capacity claims

A target request rate describes offered load. Do not present it as server
capacity unless the open-loop generator maintained its schedule, all failures
and undispatched requests were recorded, and client-side evidence shows that
the generator was not the limiting component. Assess callback-start and
socket-send lag, client CPU, queue saturation, and the independent calibration
at comparable rates. When evidence is incomplete or indicates client or
endpoint pressure, report the achieved results as observations under the stated
offered load. See the capacity-claim evidence and interpretation in
[`ARCHITECTURE.md`](./ARCHITECTURE.md).

New summaries produced by `scripts/run_experiment.py` contain absolute `csv`
and `metadata` paths because the runner resolves the output directory. Those
paths are metadata only; plotting still consumes the CSV files supplied on the
command line. Checked-in aggregate summaries use repository-relative paths for
portability; raw per-run metadata sidecars retain their captured environment
provenance.

Run its focused parser and plot-output tests with:

```sh
python3 -m unittest tests/test_plot_benchmark_results.py
```
