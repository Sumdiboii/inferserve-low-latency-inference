# InferServe v1 architecture

InferServe is a single-machine C++20 inference-serving systems prototype and
measurement harness for studying admission, dynamic batching, queueing, and
tail latency. It is not a production inference API or a general capacity
benchmark. This document describes the **intended v1 architecture** and
records implemented backend behavior below.

## Design boundaries

The server core owns request admission, bounded queues, batching, dispatch,
execution coordination, and server-side measurements. HTTP is an adapter at
the edge, not part of core inference logic. The load generator is a separate
process. Phase 10 uses its fixed-rate open-loop mode for independently
scheduled arrivals; a completion-coupled closed-loop mode is also available
for the mechanism-level comparison described below. HTTP request headers and
body share a fixed two-second receive deadline; incomplete requests receive
408 and release their client worker.

The inference backend is also behind a boundary. A synthetic backend provides
controlled, explicitly non-model work for experiments; it must never be
presented as real model inference. A later ONNX Runtime CPU backend performs
real model inference. Scheduling decides *when and where* work runs; a backend
only executes an already dispatched batch.

```mermaid
flowchart LR
    subgraph LG[Separate process: load generator]
        Arrival[Configured request arrivals]
        ClientMetrics[Client-side results]
        Arrival --> HTTPClient[HTTP client]
        HTTPClient --> ClientMetrics
    end

    subgraph Server[InferServe server process]
        HTTP[Thin HTTP adapter]
        Admission[Request lifecycle and admission]
        RQ[Bounded request queue]
        Batcher[Dynamic batcher]
        BQ[Batch dispatch queue]
        Workers[Worker pool]
        Backend[Inference backend<br/>synthetic or ONNX Runtime CPU]
        Completion[Completion and server metrics]
        HTTP --> Admission --> RQ --> Batcher --> BQ --> Workers --> Backend --> Completion
        Completion --> HTTP
    end

    HTTPClient --> HTTP
    HTTP --> HTTPClient
    Completion --> ClientMetrics
```

The diagram’s load-generator boundary is intentional: it is not an internal
server module and does not share the server’s scheduling or metrics state.

## Intended request lifecycle

Admission is the decision to accept or reject a received request. The HTTP
adapter validates the request and returns an admission response; HTTP 202
means that the request was accepted, not that inference has completed.
Execution begins only after acceptance and later scheduling. The admission
queue and batch-dispatch queue each have capacity 1024, and queue capacity
counts waiting work rather than work already executing. Invalid input,
queue-full admission, and shutdown are rejected explicitly. A dispatch-queue
overflow becomes a terminal completion failure. Accepted work is then
completed by the backend and exposed through the completion registry for
`/results/{request_id}` polling. The HTTP API intentionally returns admission
and terminal status plus timing diagnostics, not inference output tensors.
Backend numerical correctness is checked directly against reference outputs;
keeping output serialization out of the measurement API avoids conflating
inference correctness with transport payload behavior.

The runtime also exposes `GET /metrics`, a thread-safe aggregate snapshot
containing queue-wait sample count and total, dispatched batch counts by size,
execution sample count and total, and admission-rejected request count. Timing
totals are reported in nanoseconds. Counters accumulate from process startup, so clients
can compare snapshots around a workload to calculate deltas; the endpoint does
not reset counters and is not intended for high-frequency scraping. Per-request
CSV remains the source for individual latency distributions.

```mermaid
flowchart TD
    Received[Request received] --> State{Server state}
    State -- shutdown or draining --> RejectShutdown[Reject under shutdown policy]
    State -- accepting --> Admit{Admission and request-queue capacity available?}
    Admit -- no --> RejectOverload[Reject with explicit overload outcome]
    Admit -- yes --> Queue[Enter bounded request queue]
    Queue --> First[First request starts batch timeout]
    First --> Form[Dynamic batch formation<br/>size and timeout policy]
    Form --> Dispatch{Batch dispatch queue accepts batch?}
    Dispatch -- no --> DispatchPolicy[Explicit bounded-queue policy]
    Dispatch -- yes --> Worker[Worker selected by scheduler]
    Worker --> Execute[Backend executes batch]
    Execute --> Complete[Completion, response, and measurements]
    Queue --> Drain
    Form --> Drain
    Dispatch --> Drain
    Worker --> Drain
    Drain --> Complete
```

The runtime stops admission, drains the batcher, then drains and joins the
worker pool so accepted work is not silently discarded. The HTTP status and
JSON response details are implementation-level protocol behavior; benchmark
results should use the recorded success, failure, rejection, and undispatched
fields rather than infer completion from admission alone.

## Components and responsibilities

| Component | Primary responsibility | What it must not own | Relevant future phase |
| --- | --- | --- | --- |
| Foundation | Build, test, dependency, and documentation infrastructure | Request processing or inference behavior | 0 — Foundation |
| Request lifecycle and admission | Request state, validation, acceptance/rejection boundaries | Batching policy, worker ownership, transport implementation | 1 — Core types and request lifecycle |
| Bounded request queue | Hold accepted waiting requests and enforce waiting-capacity policy | In-flight accounting, batch execution, HTTP semantics | 2 — Bounded queue and concurrency |
| Backend interface and synthetic backend | Define the backend boundary and controlled synthetic execution for experiments | Claims of real model inference or scheduling | 3 — Backend interface and synthetic backend |
| Dynamic batcher | Form batches from queued requests; start timeout at the first request in a batch | Worker selection, HTTP handling, backend internals | 4 — Dynamic batcher |
| Batch dispatch queue | Buffer ready batches between batching and execution | Request admission or backend execution | 5 — Worker pool and dispatch queue |
| Worker pool and scheduler | Select workers and run dispatched batches | Batch-formation policy or transport concerns | 5 — Worker pool and dispatch queue |
| ONNX Runtime CPU backend | Execute real CPU model inference for a supplied batch | Admission, queue ownership, scheduling decisions | 6 — ONNX Runtime CPU backend |
| Thin HTTP adapter | Translate HTTP requests/responses to and from core lifecycle operations | Core queue, batching, scheduling, or inference policies | 7 — HTTP adapter |
| Load generator | Generate open-loop or completion-coupled closed-loop arrivals and client-observed measurements | Server queues, server scheduling, or server metric ownership | 8 — Open-loop load generator |
| Metrics and reporting | Record and report measurement definitions and benchmark conditions | Altering workload or scheduling behavior | 9 — Metrics, reporting and methodology hardening |
| Experiments | Run documented comparisons of policies and conditions | Quietly changing architecture or methodology | 10 — Experiments |
| Profiling and one real optimization | Profile and improve one demonstrated bottleneck with before/after evidence | Broad speculative rewrites | 11 — Profiling and one real optimization |
| Documentation and validation | Consolidate evidence, documentation, and project validation | Adding unmeasured functionality | 12 — Documentation and validation |

## Measurement model

The load generator's completion latency is measured from the scheduled arrival
to the completion observed by the client. It includes client scheduling delay,
HTTP connection setup/teardown, the admission request, completion polling, and
polling detection delay. It is therefore a client-observed end-to-end measure,
not backend execution time. The archived Phase 10 CSVs do not contain actual
batch sizes or server-stage intervals; the separately labeled instrumented
rerun exports actual batch size and admission-queue, batch-formation,
dispatch-queue, and backend-execution intervals. Those server measurements do
not include HTTP handling, client-side dispatch, or completion polling.

In open-loop mode, arrivals are scheduled independently of earlier
completions. For HTTP, request submission and terminal-result polling use
separate worker pools so a request waiting on completion polling does not occupy
a submission worker. `--concurrency` sets the number of workers in each pool;
the default is four and the CLI accepts values up to 64. The submission and
completion queues are each bounded at 1,024 entries. `actual_send_ms` remains
the legacy timestamp recorded immediately before the submission callback;
`callback_start_ms` makes that meaning explicit. `socket_send_ms` records the
time immediately before the first POST `send()` syscall, after DNS and connect.
It records a send attempt, not server receipt. Dispatch lag remains callback
start minus scheduled arrival, while scheduled-to-socket-send lag is reported
separately. Queue-full arrivals are counted as undispatched and pending-request
queue saturation; completion-queue saturation counts a submission worker that
had to wait for space. Run output and metadata include both queue capacities,
the worker count, callback and socket-send counts, HTTP admissions, and client
user/system CPU time and utilization as a percentage of one core. Completion
still includes the 10 ms polling interval and detection delay. A low configured
concurrency can limit submission or result collection, so it must be recorded
and checked when interpreting throughput. In closed-loop mode, one request is sent and
completed before the next is scheduled, so its effective offered rate falls as
completion latency rises. The two modes are not rate-matched workloads.

The CLI summary and metadata state the effective bounds. Let `W` be the
effective worker count (`min(--concurrency, request_count)`). Open-loop HTTP
uses `W` submission workers and `W` completion pollers. Its pending request and
pending completion queues each hold at most 1,024 entries. The theoretical
upper bound on outstanding admitted inferences is
`min(request_count, 1,024 + 2W)`: queued completion tasks, active pollers, and
submissions waiting for completion-queue space. At most `min(request_count,
2W)` HTTP exchanges are active concurrently. Total executor work in flight,
including unsent arrivals, is at most `min(request_count, 2,048 + 2W)`.
Open-loop simulated traffic uses one pending queue and `W` callbacks, giving a
total outstanding-work bound of `min(request_count, 1,024 + W)`. Closed-loop
traffic has at most one outstanding request. These are generator-side upper
bounds; server admission limits and failures can reduce the number actually
accepted or completed.

For HTTP runs, each CSV row records the count of fully sent completion GETs
and successfully established TCP connections attributed to that inference
request. The summary reports totals and averages per HTTP 202 admission. A
poll attempt that fails before its GET is fully sent is not counted as a
polling request; an unsuccessful connect is not counted as an established
connection. The admission POST's established connection is included in the
connection count.

Persistent HTTP connections are not enabled. The transport and server currently
close each socket after one request. The real-MLP polling comparison measured
about 2.1 TCP connections per inference at both 1 ms and 10 ms polling, with
about 1.1 completion polls per inference. This is a measured baseline, not an
estimate of the gain from reuse: no persistent-connection candidate was run.
The server uses four client workers, each of which handles one accepted socket
until that request finishes. A keep-alive loop that waits for the next request
on the same socket would hold a worker while the client waits between
completion polls. That can reduce admission capacity and would confound a
transport-only comparison. Defer a reuse benchmark until the HTTP layer can
service idle persistent sockets without pinning a client worker; then compare
latency, connections, polling, server CPU, and inference-stage timings under
the same real-model schedule.

This difference is the coordinated-omission mechanism: a completion-coupled
client does not issue arrivals during a slow interval and can under-sample the
queueing and tail latency that an independently scheduled client observes.
Phase 10.4 supports that mechanism-level interpretation only. Its runs did not
provide a controlled sustained slowdown or a rate-matched causal estimate of
the bias.

For the benchmark reports, successful goodput is the generator-side estimate
of successful dispatched measured requests divided by the interval from the
first measured scheduled arrival (or generator start when warmup is disabled)
through the latest measured request-record timestamp. Failed requests
contribute their recorded completion time; undispatched requests contribute
their dispatch-attempt time. Warmup rows remain in the CSV but are excluded from latency,
goodput, and failure summaries. `success` describes a completed inference;
goodput is undefined for a single measured arrival or a same-time burst.
HTTP rejection and terminal failure are separate outcomes, while
`undispatched` identifies requests never sent by the generator. These fields
must be reported explicitly rather than treating an HTTP 202 admission as a
successful completion.

Benchmark conditions must be reproducible and documented, including workload
shape, arrival process, batching policy, queue capacities, worker settings,
backend choice, model details when applicable, hardware/software environment,
and measurement definitions.

### Phase D performance evidence

Phase D adds a frozen, non-Identity `MatMul -> Relu -> MatMul` MLP fixture and
repeated local measurements. On this small model, 1 ms completion polling
lowered median client-observed p95 by about 7.8 ms and p99 by about 7.7 ms
compared with 10 ms polling across five paired runs, with a small increase in
client and server CPU. That is a polling-detection improvement, not faster
model execution. Batch size 8 with a 5 ms delay formed large batches but
increased latency and slightly reduced goodput. One, two, and four workers
showed no repeatable throughput gain while the shared ONNX session is
serialized. Full methods, raw data, and limits are linked from
[`docs/BENCHMARK_PLOTS.md`](./BENCHMARK_PLOTS.md).

The direct backend profile finds input packing and output scattering small
beside the ONNX Runtime call for this fixture; its very short timings are
instrumentation-sensitive and do not justify buffer reuse. The registry
microprofile does show a size-dependent admission cost: `record_pending()`
measured about 1.87 us at 4,096 retained terminal records, where its
terminal-order search runs under the registry mutex. This is a focused method
profile, not a measured end-to-end throughput gain or loss. Persistent
connection reuse remains deferred and unbenchmarked because the current
connection handler would occupy one of four HTTP workers while waiting for
another request.

These experiments establish behavior only for one small CPU model, one host,
short fixed workloads, and the stated runtime settings. They do not establish
general model performance, a server-capacity limit, or a production serving
comparison.

### When a result can support a capacity claim

A higher target rate is an offered-load setting; it is not a server capacity
measurement by itself. A capacity claim requires an open-loop run that
maintains its scheduled arrivals, records every failure and undispatched
arrival, and includes enough client-side evidence to show the load generator
was not limiting the result. Review callback-start and socket-send lag, client
CPU, queue saturation, and the independent load-generator calibration at a
comparable request rate. Report the target rate, actual dispatch/completion
counts, failures, and the evidence used to rule out client saturation together.
If any of those measurements are absent or indicate client scheduling lag,
client CPU saturation, endpoint pressure, or queue overflow, describe the
result as an observation at that offered load rather than server capacity.

Under this rule, the current experiments do not establish InferServe capacity.
The independent calibration gives a clean baseline through 500 requests/s;
at 1,000 requests/s the endpoint harness approached one CPU core, at 2,000
requests/s callback starts fell behind the schedule, and at 4,000 requests/s
the client queue filled. The older in-server sweeps do not show a stable
throughput plateau, and their archived measurements lack some of the evidence
needed to attribute a limit to the server. Their rates remain workload
observations, not capacity estimates.

The Phase 10 CSV and sidecars do not export a batch-size distribution or a
per-request batch identifier, so batch aggregation cannot be verified from
those artifacts. Phase 10.3 showed increased latency and dispatch-lag
variability at higher offered rates, but achieved throughput continued to track
offered load through 3,000 RPS; it therefore does not establish a clear
throughput plateau or definitive saturation point.

The load generator was also calibrated against a minimal loopback endpoint
that immediately acknowledged and completed requests without running
InferServe. In three repetitions it maintained 250 and 500 requests/s with no
failures or undispatched arrivals, and completed 1,000 requests/s while the
Python endpoint harness approached one CPU core. At 2,000 requests/s callback
dispatch lag rose substantially; at 4,000 requests/s the generator's pending
queue filled. The endpoint harness itself became CPU intensive above 1,000
requests/s, so these measurements establish a reproducible low-rate baseline,
not a load-generator ceiling or InferServe capacity. See the
[`Phase C.1 calibration report`](../experiment-results/phase-c-load-generator-baseline/RESULTS.md)
and its [`calibration script`](../scripts/calibrate_load_generator.py).

The experiment runner resolves output directories and writes absolute `csv`
and `metadata` path strings into newly generated summary JSON. This is current
runner behavior and makes those fields checkout-specific; checked-in summaries
may normalize them to relative paths for portability without changing results.

## Backend ownership and concurrency

The worker pool uses one shared backend instance. Its count is configurable
with the server's `--worker-count` option and defaults to one.
`BatchWorkerPool` borrows a `Backend&`; the owner constructs and loads the
backend before starting the pool, keeps it alive until the pool has shut down
and joined, and destroys it afterward. The pool does not own, clone, or
initialize separate backend instances. Since workers call `infer()`
concurrently on that shared instance, every implementation must either support
concurrent inference or synchronize inside `infer()`. `load()` is completed
before workers start.

Phase 6.3 retains one shared `Ort::Session` for the worker pool, with backend
calls serialized by a mutex. The project pins ONNX Runtime 1.20.1, and this
backend creates default `SessionOptions` without registering another execution
provider, so the session uses the CPU execution provider. In the pinned source,
the provider API documents `ConcurrentRunSupported()` as the concurrent
`InferenceSession::Run()` capability and defaults it to `true`;
`CPUExecutionProvider` does not override that method. That source contract
permits concurrent use, but the packaged binary's TSan reports led us to keep
calls serialized pending stronger runtime evidence.
[ONNX Runtime 1.20.1 execution-provider interface](https://github.com/microsoft/onnxruntime/blob/v1.20.1/include/onnxruntime/core/framework/execution_provider.h)
and [CPU execution provider declaration](https://github.com/microsoft/onnxruntime/blob/v1.20.1/onnxruntime/core/providers/cpu/cpu_execution_provider.h).

Sharing keeps the current backend interface and worker-pool ownership graph
simple. It avoids duplicating model/session state, the default per-session CPU
allocator arena, and session initialization across workers. Per-worker sessions
could isolate provider state or allow independent session configuration, but
would repeat model loading and session initialization and multiply session
resources. ONNX Runtime documents that each session normally creates its own
thread pools and allocator; multiple sessions can therefore multiply these
resources. Shared/global thread pools and allocators exist, but require
additional environment configuration. [ONNX Runtime C API overview](https://onnxruntime.ai/docs/get-started/with-c.html).

The pinned ONNX Runtime CPU provider's source contract permits concurrent
session calls, but the packaged binary is not TSan-instrumented. TSan reported
conflicting allocator accesses from concurrent `Run()` calls inside that
binary, so the backend now serializes ONNX Runtime work and `Ort::Value`
cleanup with a mutex. This is a conservative safety choice; it does not
establish that the library itself has a race. A future instrumented ONNX
Runtime build or provider-specific evidence can justify revisiting the lock.
After adding this serialization and making the server shutdown flag atomic,
the focused concurrency tests passed under ThreadSanitizer on the development
host. This validates the instrumented InferServe call paths covered by those
tests; it cannot inspect races inside the uninstrumented ONNX Runtime binary.
Per-session intra-op and inter-op thread settings remain a separate tuning
concern; with multiple sessions, their pools would need coordinated sizing to
avoid oversubscribing worker threads. [ONNX Runtime thread management](https://onnxruntime.ai/docs/performance/tune-performance/threading.html).

The ONNX Runtime session uses sequential graph execution with intra-op and
inter-op thread counts set to 1. The backend mutex currently allows only one
ONNX Runtime call at a time even when the worker pool has multiple workers.
The synthetic backend and non-ONNX portions of the pipeline can still exercise
worker concurrency. Scaling measurements should account for this serialized
ONNX path; revisit the mutex only after sanitizer-compatible concurrency
evidence is available.

The existing `SyntheticBackend` has immutable configuration and uses only
call-local results, so sharing it is safe. Tests exercise concurrent calls
through one synthetic backend and concurrent callers of one loaded
`OnnxRuntimeBackend` session, checking the results returned to each caller;
the backend mutex serializes ONNX Runtime work. The worker-pool tests also
verify concurrent success completion, conversion of backend exceptions to
terminal failures, queue draining, and completion of in-flight work during
shutdown. Additional providers and custom operators require their own
concurrency review. Worker scaling and intra-op/inter-op tuning remain
measurement work.

The worker-scaling experiment varies the inference pool size while holding
ONNX Runtime intra-op and inter-op thread counts at 1 and execution mode
sequential. Because the backend serializes work around the shared session,
worker-count scaling is measured as an end-to-end server property and is not
interpreted as parallel ONNX execution. The measured 5,000 and 10,000
requests/s workloads stayed close to offered goodput for all tested worker
counts, so they did not reveal a throughput saturation point. Higher worker
counts had lower median p95 latency in these runs, but p50 stayed nearly flat
and p99 changed less. See the
[`Phase B worker-scaling results`](../experiment-results/phase-b-worker-scaling/RESULTS.md)
for the full table and the incomplete 20,000 requests/s probe.

The `OnnxRuntimeBackend` uses the pinned ONNX Runtime CPU 1.20.1 package and
owns one environment and one session for its lifetime. `load()` inspects one
float32 input and output. Non-batch dimensions must be fixed and positive; the
leading batch dimension may be fixed or dynamic. `infer()` packs request data
in order into a contiguous tensor with the actual batch size, executes once,
then copies each output slice into the corresponding result. The original
[`Identity` fixture](../tests/data/identity_1x2.onnx) retains fixed shape
`[1, 2]` for Phase 6.1 coverage. The small
[`dynamic batch Identity fixture`](../tests/data/identity_dynamic_batch_2.onnx)
uses shape `[batch, 2]` to exercise packing and scattering across requests.
Session thread tuning and validation of production execution providers and
custom operators remain future work.

The [`dynamic-batch MLP fixture`](../tests/data/mlp_dynamic_batch_128x256x128.onnx)
provides a non-Identity CPU workload with float32 input and output shapes
`[batch, 128]`. Its graph computes `MatMul -> Relu -> MatMul` with dimensions
`128 -> 256 -> 128`; fixed deterministic weights make it a repeatable inference
fixture, not a trained model or an accuracy benchmark. Input values are
float32 vectors of length 128; output values are float32 vectors of length 128.
The model's dynamic leading dimension allows one or more requests in one
backend invocation. The batcher groups requests with matching flattened input
length, which is sufficient for this fixture's single supported per-request
shape. Its SHA-256 is
`76704be8c21aea2e5a9f8a9595dfa49d8cc6d4e960187ff4f01f7558bcfcf8c5`. The
fixture was loaded and exercised through the HTTP server with the pinned
ONNX Runtime CPU 1.20.1. Numerical reference tests and performance experiments
for this model are tracked separately. The committed ONNX file is the model
artifact used by tests and experiments; its hash identifies the exact bytes.
Its numerical reference cases are
generated by [`generate_mlp_references.py`](../scripts/generate_mlp_references.py)
using Python's standard-library float32 conversion and independent matrix
multiplication loops. The reference script uses the same fixed weight
sequences: `(((index * 17) % 31) - 15) / 128` for the first matrix and
`(((index * 13) % 37) - 18) / 128` for the second, rounded to float32. Inputs
are deterministic bounded sequences defined in that script. Regenerate the
reference data with
`python3 scripts/generate_mlp_references.py`. The C++ backend test checks both
single-request and three-request batches against these values.
The backend tests also assert that a dynamic-batch MLP accepts the documented
`[batch, 128]` shape and rejects empty batches and per-request feature vectors
with the wrong length. Existing ONNX tests cover fixed batch-one execution,
rejection of multi-request batches for that fixed-batch model, and rejection
of models with a fixed leading batch dimension greater than one.

`tests/data/identity_python_reference.txt` contains float32 inputs and expected
outputs generated by `scripts/generate_onnx_references.py` with NumPy. Regenerate
it with Python and NumPy installed by running
`python3 scripts/generate_onnx_references.py`. The ordinary C++ build and tests
consume the committed text data and do not require Python or NumPy. The ONNX
reference test compares in request order using `atol=1e-6` and `rtol=1e-5`.

## Architectural decisions

1. The batch timeout starts when the first request enters a batch.
2. Queue capacity excludes requests already in flight.
3. Shutdown supports draining outstanding accepted work.
4. Measurements distinguish end-to-end, queueing, batching, dispatch, and backend latency.
5. Synthetic inference is explicitly synthetic, never real model inference.
6. The load generator is separate; open-loop is the default experiment mode,
   and closed-loop mode is available for explicitly rate-uncoupled comparisons.
7. Benchmark conditions are reproducible and documented.
8. Scheduling is separate from backend execution.
9. HTTP transport is separate from the core inference system.
10. Queues are bounded and overload behavior is explicit.
11. The worker pool borrows one shared backend; concurrent inference is part
    of the `Backend` contract.

These are v1 design commitments. They do not assert that the corresponding
components or measurements already exist in the current repository.
