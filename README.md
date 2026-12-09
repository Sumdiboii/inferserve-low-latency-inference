<div align="center">

<a href="https://git.io/typing-svg"><img src="https://readme-typing-svg.demolab.com?font=JetBrains+Mono&weight=600&size=22&duration=2800&pause=900&color=38BDF8&center=true&vCenter=true&width=760&lines=InferServe;Inference-serving+systems+engineering;Admission+%C2%B7+Batching+%C2%B7+Backpressure+%C2%B7+Measurement" alt="InferServe typing header" /></a>

# InferServe

### A C++20 systems prototype for studying inference admission, dynamic batching, queueing, and tail latency

<p>
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white" alt="C++20" />
  <img src="https://img.shields.io/badge/CMake-3.25%2B-064F8C?logo=cmake&logoColor=white" alt="CMake 3.25 or newer" />
  <img src="https://img.shields.io/badge/Ninja-build-2C2C2C?logo=ninja&logoColor=white" alt="Ninja" />
  <img src="https://img.shields.io/badge/Linux-x86--64-FCC624?logo=linux&logoColor=111827" alt="Linux x86-64" />
  <img src="https://img.shields.io/badge/ONNX_Runtime-1.20.1-7F52FF" alt="ONNX Runtime 1.20.1" />
  <img src="https://img.shields.io/badge/tests-CTest%20%2B%20GoogleTest-2EA44F" alt="CTest and GoogleTest" />
</p>

<p><strong>InferServe turns inference serving into a measurable systems problem.</strong><br />It separates admission, queueing, dynamic batching, dispatch, execution, transport, and workload generation so their tradeoffs can be examined directly.</p>

</div>

<p align="center">
  <a href="#project-overview">Overview</a> ·
  <a href="#architecture">Architecture</a> ·
  <a href="#quick-start">Quick start</a> ·
  <a href="#benchmarking-methodology">Methodology</a> ·
  <a href="#experiments-and-results">Results</a> ·
  <a href="#limitations">Limitations</a>
</p>

## Table of contents

- [Project overview](#project-overview)
- [Key capabilities](#key-capabilities)
- [Architecture](#architecture)
- [System requirements and supported behavior](#system-requirements-and-supported-behavior)
- [Quick start](#quick-start)
- [Running InferServe](#running-inferserve)
- [Internal design and implementation](#internal-design-and-implementation)
- [Benchmarking methodology](#benchmarking-methodology)
- [Experiments and results](#experiments-and-results)
- [Reproducing the experiments](#reproducing-the-experiments)
- [Correctness, testing, and validation](#correctness-testing-and-validation)
- [Performance engineering](#performance-engineering)
- [Technology stack](#technology-stack)
- [Design decisions and tradeoffs](#design-decisions-and-tradeoffs)
- [Limitations](#limitations)
- [Roadmap](#roadmap)
- [AI disclosure](#ai-disclosure)

## Project overview

Inference serving is the system around model execution: requests must be
accepted, bounded, queued, grouped, scheduled, executed, and reported while
the service remains responsive under load. A fast model call is not enough if
the admission path overloads, a queue grows without bound, batching increases
tail latency, or the benchmark hides work through its own scheduling behavior.

InferServe is a deliberately small C++20 serving system for making those
interactions visible. It exposes an HTTP API, protects the server with bounded
queues, forms dynamic batches, dispatches them to a worker pool, and supports
both a controlled synthetic backend and ONNX Runtime CPU inference. A separate
load generator produces reproducible open-loop and closed-loop workloads,
records per-request outcomes, and preserves raw CSV, metadata, summary, and
plot artifacts.

The project investigates questions that are easy to blur together in a simple
benchmark: how much waiting helps batch formation, when queueing becomes the
dominant cost, how independent arrivals differ from completion-coupled traffic,
and which conclusions the available measurements can actually support. The
scope is a transparent single-machine research and engineering harness, not a
claim of production capacity.

The most accurate framing is a **single-machine inference-serving systems
prototype and measurement harness**. It demonstrates admission, batching,
queueing, backpressure, and workload-generation mechanics; it is not a
production inference API or a capacity benchmark. The HTTP adapter reports
terminal status and measurement diagnostics rather than returning inference
outputs by design: `/infer` acknowledges admission, and `/results/{id}` reports
completion and server-stage diagnostics. Numerical output correctness is tested
at the backend boundary against reference data; serializing model outputs over
HTTP is outside this prototype's measurement API. Phase 10's archived
measurements and Phase D's real-ONNX comparisons are local observations. Phase
D adds one frozen, small MLP fixture; it is not a representative production
model, and its results do not establish production capacity, cross-machine
performance, or general batching speedup.

## Key capabilities

| Capability | What it provides |
| --- | --- |
| Bounded admission | A bounded request queue protects the server and makes overload observable. |
| Backpressure and rejection | Invalid input, queue-full admission, and shutdown are explicit outcomes; dispatch overflow becomes a terminal queue-full failure. |
| Dynamic batching | Requests with compatible input shapes are grouped up to the configured maximum; the delay starts when the first request enters a batch. |
| Batch dispatch | A bounded dispatch queue separates batch formation from execution. |
| Worker pool | A configurable worker pool (default 1) drains dispatched batches and invokes one shared backend instance; `--worker-count` sets its size. |
| Backend abstraction | The same runtime can use controlled synthetic work or real ONNX Runtime CPU inference. |
| HTTP server | A thin adapter accepts `/infer`, exposes completion through `/results/{request_id}`, and serves aggregate runtime metrics at `/metrics`. |
| Independent load generation | Fixed-rate, burst, and Poisson patterns are available; fixed-rate is the Phase 10 open-loop workload. |
| Decoupled HTTP open-loop execution | Admission submission and terminal completion polling use separate worker pools; `--concurrency` controls each pool (default 4, maximum 64). |
| Closed-loop generation | A one-outstanding-request mode waits for completion before scheduling the next request. |
| Benchmark automation | JSON configurations, configurable repetitions (three by default in the general runner), warmup exclusion, summaries, and sidecars are handled by the existing runner. |
| Evidence artifacts | Raw request CSVs, environment metadata, summaries, SVG plots, and experiment reports remain inspectable. |

## Architecture

The server and load generator are separate processes. The generator records
client-observed events; the server owns admission, queues, batching, dispatch,
execution, and completion state.

```mermaid
flowchart LR
    subgraph Generator["Load generator process"]
        Schedule["Open-loop schedule or closed-loop next request"]
        HTTPClient["HTTP transport"]
        ClientStats["CSV, latency, throughput, dispatch lag"]
        Schedule --> HTTPClient --> ClientStats
    end

    subgraph Server["InferServe process"]
        Adapter["HTTP adapter"]
        Admission["Validation and admission"]
        RequestQueue["Bounded request queue (1024)"]
        Batcher["Dynamic batcher (max size and delay)"]
        DispatchQueue["Bounded batch dispatch queue (1024)"]
        Workers["Worker pool"]
        Backend["Synthetic or ONNX Runtime CPU backend"]
        Completion["Completion registry and runtime metrics"]

        Adapter --> Admission --> RequestQueue --> Batcher --> DispatchQueue --> Workers --> Backend --> Completion
        Completion --> Adapter
    end

    HTTPClient --> Adapter
    Adapter --> HTTPClient
```

### Request lifecycle

1. The HTTP adapter parses and validates the request. A successful admission
   returns HTTP 202 and a request ID; this is acceptance, not completion.
2. The request enters the bounded admission queue. Invalid input, queue-full
   admission, and shutdown are rejected before execution.
3. The batcher takes the first request, starts the maximum-delay timer, and
   adds compatible requests until the batch is full or the deadline expires.
4. The formed batch enters the bounded dispatch queue. A full dispatch queue
   records a terminal queue-full outcome.
5. The worker pool takes the batch and calls the shared backend. ONNX Runtime
   packs the request inputs into one tensor, executes the actual batch, and
   scatters outputs back to request order.
6. The completion registry stores the terminal result. The load generator
   polls `/results/{request_id}` until completion or failure and records the
   client-observed completion timestamp. Terminal records are retained up to
   4,096 entries or five minutes, whichever limit is reached first. A poll
   after eviction returns HTTP 404; the load generator records this explicitly
   as `completion_result_missing`, not as an inference failure or admission
   rejection. A missing result can also indicate a server restart.

The implementation details and design boundaries are documented in
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

### Architecture components

| Component | Responsibility | Important behavior or design choice | Source |
| --- | --- | --- | --- |
| Request types and statuses | Carry request data, timestamps, responses, and terminal status | Statuses distinguish success, invalid input, queue full, shutdown, and internal failure | [`core_types.hpp`](include/inferserve/core_types.hpp) |
| Admission | Validate and accept work | Admission queue capacity is 1024; accepted work is separate from in-flight execution | [`request_admission.hpp`](include/inferserve/request_admission.hpp) |
| Dynamic batcher | Build compatible batches | Delay begins with the first request; zero delay drains immediately | [`batcher.hpp`](include/inferserve/batcher.hpp) |
| Dispatch queue | Buffer formed batches | Bounded handoff between batching and execution | [`batch_dispatch_queue.hpp`](include/inferserve/batch_dispatch_queue.hpp) |
| Worker pool | Execute dispatched batches | Runtime shares one backend instance across the configured worker count (default 1) | [`batch_worker_pool.hpp`](include/inferserve/batch_worker_pool.hpp), [`server_runtime.cpp`](src/server_runtime.cpp) |
| Backend interface | Define inference ownership | Scheduling is outside the backend; `infer()` receives a complete batch | [`backend.hpp`](include/inferserve/backend.hpp) |
| Synthetic backend | Controlled non-model work | Useful for queueing experiments; it must not be presented as model inference | [`synthetic_backend.hpp`](include/inferserve/synthetic_backend.hpp) |
| ONNX Runtime backend | Real CPU model execution | Pinned ONNX Runtime 1.20.1, one shared session, dynamic batch packing/scattering | [`onnx_runtime_backend.hpp`](include/inferserve/onnx_runtime_backend.hpp) |
| HTTP adapter | Translate HTTP to core operations | `/infer` acknowledges admission; `/results/{id}` returns completion state; `/metrics` returns aggregate runtime counters | [`http_server.cpp`](src/http_server.cpp) |
| Load generator | Produce traffic and measurements | Configurable open-loop HTTP submission and polling pools; closed-loop mode has one outstanding request | [`open_loop_executor.cpp`](src/load_generator/open_loop_executor.cpp), [`closed_loop_executor.cpp`](src/load_generator/closed_loop_executor.cpp) |

## System requirements and supported behavior

InferServe currently targets Linux x86-64 with a C++20 compiler, CMake 3.25
or newer, Ninja, Python 3.8 or newer, Bash, Git, `wget`, and `sha256sum`.
The normal server build uses the pinned ONNX Runtime CPU 1.20.1 package. The
load generator and its tests can also be built without the server or ONNX
Runtime.

Supported server backends are `synthetic` and `onnx`. The ONNX backend expects
one float32 input and one float32 output; non-batch dimensions must be fixed
and positive. The leading batch dimension may be dynamic or fixed at one.
Fixed leading batch dimensions greater than one are rejected because a partial
batch may be flushed before it fills. The repository includes an Identity
fixture for shape and batching tests, plus a deterministic non-Identity MLP
fixture for CPU inference and numerical-reference tests:
[`mlp_dynamic_batch_128x256x128.onnx`](tests/data/mlp_dynamic_batch_128x256x128.onnx).
The MLP accepts one float32 vector of 128 values per request and returns 128
float32 values. Its dynamic batch dimension supports batches of compatible
requests with the same input length. The fixture computes `MatMul -> Relu ->
MatMul` with dimensions `128 -> 256 -> 128`; it uses fixed deterministic
weights and is a systems test fixture, not a trained model or an accuracy
benchmark. Its graph and reference-data details are in
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).
The HTTP load generator supports configurable input sizes from 1 to 4,096
values with `--input-size`; the Phase D MLP comparisons use 128. The values
are deterministic synthetic inputs for exercising the serving path, not a
representative application workload.

The HTTP server binds to loopback by default. Its transport is local,
synchronous request/response communication from the load generator's
perspective. It is not a distributed service, GPU runtime, model repository,
autoscaler, or production deployment platform.

## Quick start

### Prerequisites and ONNX Runtime

Install the repository-local ONNX Runtime package from the pinned, checksum-
verified archive:

```sh
./scripts/download_onnxruntime.sh
```

The script requires Bash, `wget`, `sha256sum`, and Python 3.8 or newer. CMake
expects the verified package at
`third_party/onnxruntime-linux-x64-1.20.1/` unless
`INFERSERVE_ONNXRUNTIME_ROOT` is supplied during configuration.

### Configure, build, and test

The supported presets use Ninja and write to `build/<preset>`:

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug --output-on-failure
```

The test-enabled configure downloads the pinned GoogleTest revision through
CMake FetchContent. The repository's equivalent CI workflow is:

```sh
./scripts/ci.sh
```

Other supported sanitizer/release presets are:

```sh
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure

cmake --preset asan
cmake --build --preset asan
ctest --preset asan --output-on-failure

cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan --output-on-failure
```

ASan and TSan are Linux-only and require GCC or Clang. They are validation
presets, not benchmark configurations.

### ONNX-free load-generator build

When only the standalone load generator and its tests are needed, omit the
server and ONNX-dependent targets:

```sh
cmake -S . -B build/no-onnx -G Ninja -DINFERSERVE_BUILD_SERVER=OFF
cmake --build build/no-onnx
ctest --test-dir build/no-onnx --output-on-failure
```

## Running InferServe

### Server CLI

The server accepts a positional port and these options:

| Option | Default | Meaning |
| --- | --- | --- |
| `[port]` | `8080` | Listen on loopback (`127.0.0.1`). `0` asks the OS for an ephemeral port. |
| `--backend synthetic\|onnx` | `synthetic` | Select the backend. |
| `--model <path>` | empty | Required for ONNX; invalid with Synthetic. |
| `--worker-count <N>` | `1` | Positive number of inference workers sharing the selected backend. |
| `--max-batch-size <N>` | `32` | Positive maximum batch size, capped by backend/runtime limits. |
| `--max-batch-delay-ms <N>` | `0` | Non-negative wait after the first request enters a batch. |

Use `--help` for the concise built-in syntax. The selected port is printed as
`InferServe listening on port <port>` at startup.
HTTP request parsing uses a fixed two-second deadline covering the request
headers and body; incomplete requests receive `408 Request Timeout`, releasing
the client worker. The deadline is not currently configurable.

### Synthetic backend

```sh
build/debug/inferserve 18080 \
  --backend synthetic \
  --max-batch-size 8 \
  --max-batch-delay-ms 0
```

### ONNX Runtime CPU backend

The executable links to the repository-local shared library. Set the library
path when the runtime directory is not already visible to the dynamic loader:

```sh
export LD_LIBRARY_PATH="$PWD/third_party/onnxruntime-linux-x64-1.20.1/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
build/debug/inferserve 18083 \
  --backend onnx \
  --model tests/data/identity_dynamic_batch_2.onnx \
  --max-batch-size 8 \
  --max-batch-delay-ms 0
```

The server must be running before an HTTP load-generator run begins. In a
second terminal, the smallest useful HTTP example is:

```sh
build/debug/inferserve_load_generator fixed-rate 100 50 \
  --warmup-count 10 \
  --http 127.0.0.1 18083 \
  --csv /tmp/inferserve-requests.csv
```

The generator sends `/infer`, receives the request ID, and polls
`/results/{request_id}` until completion. Each HTTP exchange opens and closes a
TCP connection, so the measured completion latency includes connection and
polling overhead.

The server also exposes a process-wide aggregate snapshot at
`GET /metrics`. It returns queue-wait and execution sample counts and total
nanoseconds, dispatched batch counts keyed by batch size, and admission
rejections. Values accumulate since process start and are snapshots of the
server runtime; they are not per-experiment counters. Query this endpoint
before and after a workload to compare deltas. It is intended for inspection,
not high-frequency polling, and does not replace per-request CSV data.

### Load-generator patterns

```text
inferserve_load_generator fixed-rate <count> <rate-per-second> [options]
inferserve_load_generator burst <count> [options]
inferserve_load_generator poisson <count> <rate-per-second> <seed> [options]
inferserve_load_generator closed-loop <count> [options]

options:
  --warmup-count <N>
  --input-size <N>
  --concurrency <N>
  --poll-interval-ms <N>
  --http <host> <port>
  --csv <file>
```

`--warmup-count` defaults to zero and must be less than the total count.
`--input-size` defaults to 2 and sends that many deterministic `1.0` values in
each HTTP input vector; it supports model fixtures with other fixed feature
counts, including the 128-value MLP used by the Phase D baseline. Values from 1
through 4096 are accepted.
Without `--http`, requests are simulated locally. Closed-loop mode sends one
request, waits for its completion, and then schedules the next request; it has
no fixed offered-rate argument.

## Internal design and implementation

The server runtime loads the backend, starts the batcher and a worker pool,
runs the HTTP adapter, then stops admission and drains processing during
shutdown. `--worker-count <N>` configures the inference pool and defaults to
1. The key modules are:

| Area | Implementation | Notes |
| --- | --- | --- |
| Lifecycle and completion | [`core_types.hpp`](include/inferserve/core_types.hpp), [`completion_registry.hpp`](include/inferserve/completion_registry.hpp) | Carries request state and terminal results to polling clients; terminal history is bounded by count and age. |
| Admission and queueing | [`request_admission.hpp`](include/inferserve/request_admission.hpp), [`bounded_queue.hpp`](include/inferserve/bounded_queue.hpp) | Bounded waiting capacity and explicit rejection. |
| Batching | [`batcher.hpp`](include/inferserve/batcher.hpp) | Compatible requests are grouped up to the configured size/deadline. |
| Dispatch and execution | [`batch_dispatch_queue.hpp`](include/inferserve/batch_dispatch_queue.hpp), [`batch_worker_pool.hpp`](include/inferserve/batch_worker_pool.hpp) | Separates forming a batch from running it. |
| Backend boundary | [`backend.hpp`](include/inferserve/backend.hpp), [`synthetic_backend.hpp`](include/inferserve/synthetic_backend.hpp), [`onnx_runtime_backend.hpp`](include/inferserve/onnx_runtime_backend.hpp) | One shared backend is borrowed by the worker pool. |
| HTTP | [`http_server.cpp`](src/http_server.cpp) | Four client worker threads, `/infer`, `/results/{id}`, and `/metrics` routes. |
| Load generation | [`traffic_pattern.cpp`](src/load_generator/traffic_pattern.cpp), [`open_loop_executor.cpp`](src/load_generator/open_loop_executor.cpp), [`closed_loop_executor.cpp`](src/load_generator/closed_loop_executor.cpp) | Scheduling is outside server state. |
| Transport and statistics | [`http_transport.cpp`](src/load_generator/http_transport.cpp), [`performance_stats.cpp`](src/load_generator/performance_stats.cpp), [`dispatch_lag.cpp`](src/load_generator/dispatch_lag.cpp) | Completion polling, latency, throughput, failures, and send lag. |

## Benchmarking methodology

The benchmark methodology is designed to expose serving behavior without
confusing admission with completed inference.

### Workload modes

- **Open-loop:** fixed-rate arrivals are scheduled independently of earlier
  completions. By default, four load-generator workers start request callbacks;
  `--concurrency` changes this count (up to 64). The effective worker count is
  the smaller of configured concurrency and total request count. HTTP mode uses
  that many submission workers and completion pollers. Each bounded queue holds
  at most 1,024 entries; the CLI summary and metadata show queue and in-flight
  limits for each run.
- **Closed-loop:** one request is outstanding at a time. The next request is
  scheduled only after the previous request's completion result is observed.
  Its effective offered rate therefore falls when latency rises.
- **Warmup:** leading requests execute in the same invocation but are excluded
  from latency, throughput, dispatch-lag, and failure summaries. They remain in
  the raw CSV.
- **Repetitions:** the JSON runner executes each named configuration three
  times. Summaries report the median, minimum, and maximum of the per-run
  percentiles and throughput.

### Measurements

| Metric | Definition and interpretation |
| --- | --- |
| Completion latency | `completion_ms - scheduled_arrival_ms` for successful dispatched measured requests. This is client-observed end-to-end latency, including client scheduling, TCP setup/teardown, admission, polling, and detection delay. |
| Server stage times | New runs export server admission-queue wait, batch-formation wait, dispatch-queue wait, and backend execution duration in nanoseconds, plus the actual batch size, per request. These are server-measured intervals; they do not include client-side scheduling or HTTP/polling time. |
| Backend time | The `server_execution_ns` CSV field measures the backend call interval, not the full request latency. The Phase 10 archived CSVs predate this instrumentation and do not contain it. |
| Successful goodput | Successful dispatched measured requests divided by the interval from the first measured scheduled arrival (or generator start without warmup) through the latest measured request-record timestamp. Failed requests contribute their recorded completion time; undispatched requests contribute their dispatch-attempt time. Undefined for a single arrival or same-time burst; it is not a server-side counter. |
| Callback start lag | `callback_start_ms - scheduled_arrival_ms` (also preserved as `actual_send_ms` for compatibility). It measures load-generator callback scheduling delay. |
| Socket-send lag | `socket_send_ms - scheduled_arrival_ms`, timestamped immediately before the first HTTP POST `send()` syscall. It includes callback delay, DNS, and connect; it records a client send attempt, not server receipt. |
| Client CPU | User and system CPU seconds plus total CPU as a percentage of one core, reported in run output and metadata when the platform exposes process CPU accounting. |
| Queue and in-flight limits | HTTP open-loop mode has at most `min(request_count, 1,024 + 2W)` outstanding admitted inferences and `min(request_count, 2W)` active HTTP exchanges, where `W = min(concurrency, request_count)`. Total executor work is at most `min(request_count, 2,048 + 2W)`. Simulated open-loop work is bounded by `min(request_count, 1,024 + W)`; closed-loop has at most one outstanding request. The output and metadata report the effective limits and both queue capacities. |
| Queue saturation | Per-run counts for arrivals dropped by the bounded request queue and submissions that waited for space in the bounded completion queue. |
| Polling and connections | Per-request CSV counts of fully sent completion GET requests and established TCP connections, plus run totals and averages per HTTP 202 admission. A failed connection does not count as established; a GET not fully sent does not count as a poll request. |
| Success | A request whose completion result reports successful inference. HTTP 202 alone means admission. |
| Rejection/failure | HTTP rejection, terminal failure, or other unsuccessful result recorded separately from successful throughput. |
| Undispatched | A request never sent by the load generator, for example because its pending client queue was full. |

The plots and CSV semantics are documented in
[`docs/BENCHMARK_PLOTS.md`](docs/BENCHMARK_PLOTS.md). New request CSVs export
actual batch size and server stage timings. Existing Phase 10 artifacts were
generated before that instrumentation and cannot be retroactively used to
confirm batch composition or separate server time from client-observed time.

### Coordinated omission

Completion-coupled closed-loop traffic stops presenting independent arrivals
during a slow response. It can therefore under-sample queueing and tail
latency compared with an independently scheduled open-loop workload. Phase
10.4 demonstrates this scheduling mechanism, especially in the revised 1 ms
delay comparison, but it is not a rate-matched causal estimate: the modes have
different effective offered loads and concurrency.

## Experiments and results

All Phase 10 experiments use HTTP transport, completion polling, 1,100 total
requests, 100 warmup requests, 1,000 measured requests, and three repetitions
unless stated otherwise. Values below are medians across per-run metrics; ranges
are the minimum and maximum repetition values.

### Phase 10.1 — batching off versus batching on

**Question.** Does enabling the dynamic batching path change latency or
throughput under a fixed 500 RPS workload?

**Setup.** Synthetic and ONNX Runtime CPU backends were each compared with
batching off and on. The ONNX runs used the dynamic identity fixture. All runs
were fixed-rate open-loop.

| Configuration | p50 ms | p95 ms | p99 ms | Throughput req/s |
| --- | ---: | ---: | ---: | ---: |
| Synthetic off | 535.617 (456.915–552.631) | 942.180 (847.081–975.322) | 977.601 (882.080–1008.575) | 335.169 (332.068–346.382) |
| Synthetic on | 529.725 (520.266–557.214) | 967.007 (921.722–982.708) | 1002.369 (954.846–1022.638) | 332.983 (329.523–337.440) |
| ONNX off | 1.048 (0.879–1.133) | 14.159 (13.950–17.140) | 21.601 (21.210–29.655) | 500.244 (497.642–500.246) |
| ONNX on | 1.084 (0.905–1.191) | 12.293 (11.951–13.038) | 17.056 (15.444–17.783) | 500.220 (500.177–500.282) |

The ONNX workload sustained approximately the offered rate. Synthetic runs
completed below 500 RPS, but the archived data cannot establish server
saturation because client concurrency and completion polling are confounds.
Batching-on versus batching-off overlapped.
The ONNX tail medians were slightly lower with batching enabled, but the
archived artifacts do not prove a batching effect because formed batch sizes
were not exported.

Details and raw artifacts: [`phase-10-1/RESULTS.md`](experiment-results/phase-10-1/RESULTS.md), [`phase-10-1/`](experiment-results/phase-10-1/).

![Phase 10.1 latency](experiment-results/phase-10-1/plot/latency_percentiles.svg)

![Phase 10.1 throughput](experiment-results/phase-10-1/plot/throughput.svg)

### Phase 10.2 — historical, confounded maximum-delay comparison

This archived comparison records latency and throughput at maximum batch
formation delays of 0, 1, and 5 ms. All three server instances ran
concurrently, so the conditions were not isolated and delay was not
demonstrated to be the only effective difference.

**Setup.** ONNX Runtime CPU, `identity_dynamic_batch_2.onnx`, maximum batch
size 8, and fixed 500 RPS open-loop traffic. Delay was the only intended
configuration difference, but concurrent server activity could affect host
contention and scheduling.

| Maximum delay | p50 ms | p95 ms | p99 ms | Throughput req/s |
| ---: | ---: | ---: | ---: | ---: |
| 0 ms | 0.941 (0.835–2.251) | 12.664 (12.371–34.038) | 22.428 (16.249–40.691) | 498.630 (498.197–499.835) |
| 1 ms | 477.096 (438.689–491.080) | 889.684 (765.010–950.366) | 926.394 (801.031–992.848) | 341.300 (332.710–356.341) |
| 5 ms | 528.427 (520.083–599.074) | 974.941 (959.598–1060.639) | 1016.865 (987.510–1102.065) | 330.319 (322.160–333.854) |

The recorded 1 ms and 5 ms runs had higher completion latency and lower
completed-request throughput than the 0 ms runs. This is an observed
association in a confounded historical comparison, not evidence that delay
alone caused the differences. The archived runs do not establish an optimal
delay or prove that formed batches changed: batch composition was not exported,
the servers ran concurrently, and there were only three repetitions.

Details: [`phase-10-2/RESULTS.md`](experiment-results/phase-10-2/RESULTS.md).

![Phase 10.2 latency](experiment-results/phase-10-2/latency_percentiles.svg)

![Phase 10.2 throughput](experiment-results/phase-10-2/throughput.svg)

### Phase 10.3 — increasing offered load

**Question.** At what offered rate does achieved throughput stop scaling and
latency begin to rise substantially?

**Setup.** ONNX Runtime CPU, dynamic identity model, batch size 8, delay 0 ms,
fixed-rate open-loop HTTP traffic, and rates from 100 through 3,000 RPS. The
final matrix contains 8 rates × 3 repetitions = 24 successful runs.

| Offered RPS | p50 ms | p95 ms | p99 ms | Achieved req/s | Median dispatch lag ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 1.630 | 11.387 | 11.958 | 100.082 | 0.29 |
| 250 | 1.512 | 11.957 | 12.320 | 249.531 | 0.20 |
| 500 | 1.381 | 24.619 | 33.987 | 495.855 | 0.22 |
| 750 | 1.001 | 40.112 | 49.125 | 748.921 | 0.16 |
| 1,000 | 0.860 | 36.341 | 43.445 | 994.485 | 0.15 |
| 1,500 | 0.536 | 14.585 | 23.122 | 1,500.150 | 0.09 |
| 2,000 | 3.481 | 78.695 | 83.698 | 1,969.904 | 0.17 |
| 3,000 | 1.700 | 67.951 | 73.551 | 2,934.565 | 0.70 |

Latency tails and dispatch-lag variability increased at higher rates, but
throughput continued to track offered load through 3,000 RPS. This is evidence
of increased variability, not a demonstrated throughput plateau or definitive
saturation point. The p50 values are non-monotonic and should not be treated as
a capacity curve.

Details and plots: [`phase-10-3/RESULTS.md`](experiment-results/phase-10-3/RESULTS.md), [`phase-10-3/`](experiment-results/phase-10-3/).

![Phase 10.3 latency](experiment-results/phase-10-3/latency_vs_offered_load.svg)

![Phase 10.3 throughput](experiment-results/phase-10-3/throughput_vs_offered_load.svg)

![Phase 10.3 dispatch lag](experiment-results/phase-10-3/dispatch_lag_vs_offered_load.svg)

### Phase 10.4 — open-loop versus closed-loop

**Question.** Does completion-coupled generation change offered load and the
latency observed under independently scheduled traffic?

#### Original zero-delay baseline

Both modes used ONNX Runtime CPU, batch size 8, delay 0 ms, and 500 RPS as the
open-loop target. Closed-loop had one outstanding request and no fixed rate.

| Mode | p50 ms | p95 ms | p99 ms | Throughput req/s | Effective scheduled req/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Open-loop, 500 RPS | 1.074 (0.874–1.186) | 11.660 (11.542–12.107) | 14.312 (14.261–15.032) | 500.219 (499.945–500.285) | 500 |
| Closed-loop | 0.240 (0.147–0.511) | 10.565 (1.543–11.429) | 11.707 (11.461–11.924) | 1,007.118 (505.966–1,381.828) | 1,001 (518–1,419) |

The baseline confirms the scheduling difference but did not create a controlled
sustained slowdown or a rate-matched comparison. It supports a mechanism-level
interpretation only. See [`phase-10-4/RESULTS.md`](experiment-results/phase-10-4/RESULTS.md).

![Phase 10.4 baseline latency](experiment-results/phase-10-4/latency_percentiles.svg)

![Phase 10.4 baseline throughput](experiment-results/phase-10-4/throughput.svg)

#### Revised 1 ms delay comparison

The revised run kept the workload identical between modes and used the
CLI-supported 1 ms maximum batch delay to create a measurable slowdown.

| Mode | p50 ms | p95 ms | p99 ms | Throughput req/s | Effective scheduled req/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Open-loop, 500 RPS, 1 ms | 480.147 (448.502–502.515) | 882.519 (823.443–914.653) | 916.211 (850.216–953.215) | 342.564 (337.563–350.759) | 500 |
| Closed-loop, 1 ms | 11.932 (11.913–12.087) | 12.534 (12.442–12.676) | 12.778 (12.651–12.871) | 83.752 (82.755–83.891) | 84 |

Open-loop traffic continued to schedule 500 RPS while dispatch lag and
completion latency grew. Closed-loop traffic reduced its effective generation
rate to approximately 83–84 RPS and consequently observed much lower latency.
This demonstrates the measurement mechanism and its consequence under this
condition; it is not a rate-matched comparison or a general capacity law.

Details and revised artifacts: [`phase-10-4/revised-delay-1ms/RESULTS.md`](experiment-results/phase-10-4/revised-delay-1ms/RESULTS.md), [`phase-10-4/revised-delay-1ms/`](experiment-results/phase-10-4/revised-delay-1ms/).

![Phase 10.4 revised latency](experiment-results/phase-10-4/revised-delay-1ms/latency_percentiles.svg)

![Phase 10.4 revised throughput](experiment-results/phase-10-4/revised-delay-1ms/throughput.svg)

### Instrumented Phase 10 rerun

The instrumented rerun preserved the historical Phase 10 artifacts and added
actual batch size plus server admission-queue, batch-formation, dispatch-queue,
and backend execution intervals to new CSVs. Under 500 RPS open-loop traffic
with a 1 ms batch delay, batches were mostly size four, while median client
dispatch lag was about 483 ms and measured server admission-queue wait and
backend execution were each below 0.1 ms on average. This points to generator
dispatch delay—not hundreds of milliseconds of server queueing—as the main
source of the large observed latency in that configuration. These findings
apply to this Debug build, model, and local workload only.

The delay-0 offered-load sweep tracked up to 3,000 RPS but showed run-to-run
tail variability and does not establish a general capacity limit. Full
methodology and results: [`phase-10-instrumented/RESULTS.md`](experiment-results/phase-10-instrumented/RESULTS.md).

### Release validation of the 1 ms open/closed comparison

A Release-build rerun kept the original workload settings and ran the server
conditions sequentially. Open-loop still showed a median client dispatch lag
of about 488 ms (415–531 ms across three repetitions), while server admission
queue wait and backend execution averaged about 0.04 ms and 0.07 ms. Closed-loop
observed about 11 ms median completion latency and 90 completed requests/sec,
consistent with one outstanding request and the 10 ms HTTP polling interval.
The open-loop results varied materially across repetitions and do not establish
server capacity. The result and raw artifacts are in
[`phase-10-release-1ms-open-vs-closed/RESULTS.md`](experiment-results/phase-10-release-1ms-open-vs-closed/RESULTS.md).

### Release rerun with decoupled HTTP submission and polling

The load generator now submits open-loop HTTP requests independently of its
completion-polling workers. With concurrency 16, the same Release workload
tracked the 500 requests/sec target: median completed throughput was about 498
requests/sec across three repetitions, with median dispatch lag around 0.1 ms.
Almost all measured requests formed singleton batches; this run
does not support a claim that the 1 ms delay produced larger batches or a
batching speedup. The 10 ms polling interval remains visible: client-observed
median latency was about 11 ms. These are local results for this model and
workload, not a server capacity limit. Full results and CSVs:
[`phase-10-release-1ms-open-vs-closed-decoupled/RESULTS.md`](experiment-results/phase-10-release-1ms-open-vs-closed-decoupled/RESULTS.md).

### Phase 11 — controlled batching comparison

A matched Release run at 2,000 requests/sec reliably formed batches: 2,988 of
3,000 measured requests belonged to size-eight batches. The identity-model
comparison did not show a batching benefit: the enabled condition had about
2% lower generator-observed goodput and higher client-observed latency, with
about 1.76 ms mean batch-formation time. The 10 ms HTTP polling interval
contributes to client latency, so the full end-to-end difference should not be
attributed to server batching alone. This is a local three-repetition
comparison, not a general performance or capacity claim. Methodology, stage
timings, configuration, metadata, and raw CSVs:
[`phase-11-batching-comparison/RESULTS.md`](experiment-results/phase-11-batching-comparison/RESULTS.md).

### Phase C.1 — independent load-generator calibration

The Release load generator was measured against a minimal local HTTP endpoint
that acknowledges each request and immediately reports successful completion,
without InferServe's inference pipeline. At 250 and 500 requests/sec, all three
repetitions maintained the schedule and completed all 2,000 measured requests
without failures or undispatched arrivals. At 1,000 requests/sec, all requests
completed, but the Python endpoint harness approached one logical CPU. At
2,000 requests/sec callback starts fell behind schedule, and at 4,000 the
generator's pending-request queue filled. The endpoint harness itself exceeded
one logical CPU at those higher rates, so these results do not isolate a
maximum load-generator rate or establish server capacity. Method, per-rate
metrics, and raw artifacts are in
[`phase-c-load-generator-baseline/RESULTS.md`](experiment-results/phase-c-load-generator-baseline/RESULTS.md).

### Phase C.6 — completion polling interval

The HTTP load generator accepts `--poll-interval-ms <N>` and keeps 10 ms as
the default. A three-repetition synthetic-server comparison at 100 scheduled
arrivals/sec found that 1 ms reduced median latency slightly but raised server
CPU from 6.22% to 18.35% of one core and polling from 3.00 to 15.61 requests
per inference relative to 10 ms. At 25 and 50 ms, server CPU and polling fell
further, while client-observed latency increased. No measured requests failed
or went undispatched. These local synthetic-backend results support retaining
10 ms as a balanced default; they do not establish ONNX performance or server
capacity. Method, full per-run data, and reproduction instructions are in
[`phase-c-poll-interval/RESULTS.md`](experiment-results/phase-c-poll-interval/RESULTS.md).

### Phase C.7 — capacity-claim evidence

Higher target rates are reported as offered load, not server capacity, unless
the open-loop schedule was maintained, every failure and undispatched request
was recorded, and client-side evidence rules out the generator as the limit.
That evidence includes callback and socket-send lag, client CPU, queue
saturation, and independent generator calibration at comparable rates. The
current calibration supports a clean baseline through 500 requests/sec, but
does not isolate the generator or endpoint at higher rates; existing in-server
sweeps also do not establish a stable throughput plateau. Therefore, none of
the current results is presented as an InferServe capacity figure. The
reporting rule and supporting evidence are documented in
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

### Consolidated interpretation

InferServe's experiments show that queueing and batching policy can dominate
client-observed completion latency even when the backend model itself is
small, but the instrumented reruns show client-generator dispatch can also
dominate the measured latency. The experiments show why workload generation is
part of measurement design: open-loop traffic preserves an independent arrival
schedule, while closed-loop traffic reduces offered load as responses slow. The
evidence is strongest as a comparison of mechanisms and observed behavior under
fixed local conditions; it does not establish a universal batching policy,
production capacity, or general saturation threshold.

## Reproducing the experiments

### 1. Build the benchmark executable

From a clean checkout:

```sh
./scripts/download_onnxruntime.sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug --output-on-failure
```

Set the ONNX Runtime library path before launching an ONNX server:

```sh
export LD_LIBRARY_PATH="$PWD/third_party/onnxruntime-linux-x64-1.20.1/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

### 2. Start the server separately

The JSON runner launches the load generator and does not start or configure an
InferServe server. Start the server with the command recorded in the relevant
experiment artifact, then ensure its port matches the configuration.

For example, Phase 10.1 ONNX uses:

```sh
build/debug/inferserve 18083 \
  --backend onnx \
  --model tests/data/identity_dynamic_batch_2.onnx \
  --max-batch-size 8 \
  --max-batch-delay-ms 0
```

### 3. Run a checked-in configuration

The runner resolves each configuration's relative `load_generator` and
`output_dir` from the configuration file's directory:

```sh
python3 scripts/run_experiment.py experiments/phase-10-1-onnx-on.json
```

The runner executes each named configuration three times and writes:

- one `requests.csv` per repetition;
- one `requests.csv.metadata.json` sidecar per CSV;
- `experiment-summary.json` with run status and aggregates, including each
  run's actual batch-size histogram, server-stage timing distributions, and
  provenance.

The summary keeps timing scopes in separate fields. Per-run
`client_observed_latency_ms` contains p50, p95, and p99 from scheduled arrival
to observed completion; this includes client dispatch delay, HTTP exchanges,
and completion-poll detection. Per-run `server_stage_timings_ms` summarizes
server-reported queue wait, batch wait, dispatch wait, and execution durations
from the request CSV. Those fields are nanoseconds in the CSV and milliseconds
in the summary. Server-stage timings are not components to add to or substitute
for client-observed latency.

The batch-size histogram counts measured request rows by the actual batch size
reported by the server; it excludes warmup rows and rows without a batch-size
measurement. Each server-stage summary reports mean, median, p50, p95, minimum,
maximum, and sample count. Configuration aggregates keep the scopes distinct:
`client_observed_latency_ms` summarizes each successful run's latency
percentiles, while `server_stage_mean_ms_across_runs` summarizes successful
runs' server-stage means. The histogram sums measured request rows across
successful runs.

Every run entry also carries a `provenance` object beside its measurements.
It includes the declared run configuration, resolved server configuration
(including model and executable hashes when applicable), source revision and
dirty-tree fingerprint, and configuration/executable hashes. The embedded
`load_generator_metadata` records environment details such as compiler, OS,
CPU, and runtime settings. A synthetic run has a null model hash. If no valid
metadata sidecar was produced, that embedded field remains null while the
declared configuration and source provenance are still available.

The runner checks each CSV's non-empty request-row total against the configured
`count`, and its warmup-row total against `warmup_count`. A mismatch marks that
run failed. Run and configuration summaries expose request, warmup, measured,
and batch-size-observation counts. The histogram total must equal the number of
measured rows with a reported batch size; measured rows without one are counted
separately. Configuration and top-level row totals include valid CSV artifacts
from successful runs, while request failures recorded as CSV rows remain part
of those row totals.

Failed attempts remain in each configuration's `runs` array with their exit
code, failure detail, CSV/metadata paths, and booleans showing whether each
artifact exists. A configuration is `incomplete` unless all three repetitions
succeed; `successful_runs` and `failed_runs` are explicit. Aggregate latency,
throughput, and server timings use successful runs only, so review the
incomplete status and failed-run entries alongside aggregate values. Partial
CSV and metadata files from a failed attempt remain available at the reported
paths.

Checked-in configurations are available for:

- [`phase-10-1-onnx-on.json`](experiments/phase-10-1-onnx-on.json)
- [`phase-10-1-synthetic-on.json`](experiments/phase-10-1-synthetic-on.json)
- [`phase-10-2-onnx-delay.json`](experiments/phase-10-2-onnx-delay.json)
- [`phase-10-3-onnx-load.json`](experiments/phase-10-3-onnx-load.json)
- [`phase-10-4-open-vs-closed.json`](experiments/phase-10-4-open-vs-closed.json)
- [`phase-10-4-revised-delay-1ms.json`](experiments/phase-10-4-revised-delay-1ms.json)
- [`phase-10-release-1ms-open-vs-closed.json`](experiments/phase-10-release-1ms-open-vs-closed.json)
- [`phase-10-release-1ms-open-vs-closed-decoupled.json`](experiments/phase-10-release-1ms-open-vs-closed-decoupled.json)
- [`phase-11-batching-disabled.json`](experiments/phase-11-batching-disabled.json)
- [`phase-11-batching-enabled.json`](experiments/phase-11-batching-enabled.json)
- [`phase-b-worker-scaling-5000.json`](experiments/phase-b-worker-scaling-5000.json)
- [`phase-b-worker-scaling.json`](experiments/phase-b-worker-scaling.json)
- [`phase-d-baseline.json`](experiments/phase-d-baseline.json)
- [`phase-d-low-latency.json`](experiments/phase-d-low-latency.json)

The runner supports `--load-generator` and `--output-dir` overrides. Newly
generated summaries contain absolute `csv` and `metadata` path strings because
the runner resolves them; the checked-in summaries have been normalized to
relative paths for portability.
Use `--run-name <name>` to run one workload definition when server conditions
must be started and stopped sequentially.
Each open-loop run may set `concurrency` from 1 to 64; it sets the worker count
for both HTTP admission submission and completion polling. Omitted values use
the default of four. Closed-loop traffic remains one outstanding request.
HTTP experiment configurations should also declare a `server` object with
`backend`, `max_batch_size`, `max_batch_delay_ms`, and optional `worker_count`
(default 1); ONNX runs additionally declare `model`, and may record the server
`executable`. Worker count and the ONNX session's fixed intra-op/inter-op
thread counts and sequential execution mode are written to metadata. Model and
executable paths are resolved from the repository root and hashed into
metadata. These are declared settings: the runner does not launch or verify the
server process. Legacy HTTP configurations without this object warn and
retain null server metadata.

The worker-count scaling experiment is defined in
[`phase-b-worker-scaling.json`](experiments/phase-b-worker-scaling.json). It
holds the ONNX model, batch size, offered request rate, and load-generator
concurrency constant while varying inference workers from 1 to 8. Start the
matching server process with each declared worker count and port before
running that named configuration. The ONNX backend currently serializes calls
to its shared session, so these measurements describe worker count around the
serialized backend path and do not claim concurrent ONNX execution.
Measured results, interpretation, and the incomplete higher-load probe are in
[`phase-b-worker-scaling/RESULTS.md`](experiment-results/phase-b-worker-scaling/RESULTS.md).

### 4. Generate plots and inspect artifacts

The general plotting script compares one Synthetic CSV and one ONNX CSV:

```sh
python3 scripts/plot_benchmark_results.py \
  --synthetic synthetic.csv \
  --onnx onnx.csv \
  --output-dir plots
```

It produces `latency_percentiles.svg` and `throughput.svg`. The Phase 10.2,
10.3, and 10.4 directories also contain experiment-specific `plot_results.py`
scripts and pre-generated plots for their multi-configuration comparisons.
Those scripts consume the existing summaries/CSVs and should be treated as
experiment-specific reporting tools, not replacements for the general parser.

## Correctness, testing, and validation

The C++ test targets cover request lifecycle, HTTP behavior, runtime metrics,
server option parsing, completion handling, batching/worker interactions, and
the load-generator executors, transport, CSV export, dispatch lag, traffic
patterns, and performance statistics. CTest also registers the Python parser
and experiment-runner tests.

Latest local verification (2026-12-09): all 148 discovered CTest tests passed
in the Release validation build, including the C++ and Python tests. The
standalone ONNX Runtime batch benchmark previously completed for batch sizes 1
and 3 with output checksum `3850.000000`; its one-run latency sample is
recorded in [`benchmarks/README.md`](benchmarks/README.md). That microbenchmark
is a smoke measurement and should not be treated as a portable performance
baseline.
The focused concurrency tests also passed under ThreadSanitizer after the
backend serialization and atomic shutdown-flag changes. The ONNX Runtime
binary is not sanitizer-instrumented, so this does not validate its internal
allocator accesses, and the ASan test preset suppresses a 192-byte exit-time
leak inside `libonnxruntime.so` via
[`tests/lsan_onnxruntime.supp`](tests/lsan_onnxruntime.supp) while keeping
LeakSanitizer active for all InferServe code. CI now runs the full CTest suite
under AddressSanitizer and the server-labeled C++ tests under ThreadSanitizer;
the latter builds the server with the pinned ONNX Runtime dependency enabled.

Run the full configured test suite with:

```sh
ctest --preset debug --output-on-failure
```

Focused Python plot tests can be run directly:

```sh
python3 -m unittest tests/test_plot_benchmark_results.py
```

ASan and TSan presets provide additional memory and concurrency validation on
Linux with GCC or Clang. These tests establish implementation behavior for the
covered cases; they do not prove production capacity, backend performance on
other models, or a universal saturation threshold.

## Performance engineering

InferServe treats performance as a systems interaction rather than a single
model timing. The relevant variables are:

- **Scheduling:** independent arrivals versus completion-coupled generation.
- **Queueing:** bounded admission and dispatch queues make pressure visible.
- **Batching:** waiting can increase batch opportunity while adding completion
  latency.
- **Concurrency:** `--worker-count` controls the inference pool over one shared
  backend; it defaults to one worker.
- **Throughput:** the reported value is successful completed work per measured
  client completion window.
- **Tail latency:** p95 and p99 expose queueing and scheduling variability that
  p50 can hide.
- **Measurement:** dispatch lag and completion polling show client-visible
  behavior, not isolated backend execution.

The Phase 10 results show meaningful latency tradeoffs and variability under
the selected local workload. They intentionally stop short of unsupported
claims about production performance or superiority over other serving systems.

The first Phase D baseline uses the checked-in non-Identity MLP through the
real HTTP and ONNX Runtime path. Its experiment configuration, repeated
measurements, source and environment metadata, and interpretation are recorded
in [`phase-d-baseline/RESULTS.md`](experiment-results/phase-d-baseline/RESULTS.md).
It is a small local reference workload, not a server-capacity claim.

Phase F adds correctness and sanitizer coverage; it does not add new
performance measurements. The performance conclusions below remain tied to
the Phase D workloads and their stated limitations.

A five-pair comparison on that same real-model workload found that 1 ms
completion polling reduced median client-observed p95 by 7.835 ms (about
73.5%) and p99 by 7.734 ms (about 58%) versus 10 ms. The p50 and measured
backend execution time did not improve; client CPU increased by about 1.5
percentage points of one core. This supports 1 ms as an optional tail-latency
tuning for this workload, not a faster-inference or capacity claim. The
reproduction command, paired run ranges, and raw data are in
[`phase-d-poll-interval/RESULTS.md`](experiment-results/phase-d-poll-interval/RESULTS.md).
The measured low-latency setting is preserved as a runnable profile in
[`phase-d-low-latency.json`](experiments/phase-d-low-latency.json): it keeps
batching disabled and sets the load generator to poll every 1 ms. Start the
server with the profile's ONNX model and server settings, then run:

```sh
python3 scripts/run_experiment.py experiments/phase-d-low-latency.json \
  --load-generator build/release/inferserve_load_generator \
  --output-dir experiment-results/phase-d-low-latency
```

A paired real-MLP batching comparison confirmed that batches of eight formed
for 99.04% of measured requests at a 2,000 requests/s offered load. In this
workload, batching increased median p50/p95/p99 by 2.261/3.027/1.784 ms and
reduced median goodput by about 0.6%, while all requests still completed.
Batching is therefore a functioning mechanism, but this small model did not
benefit from it. The five paired runs, batch-size histogram, stage timings,
and reproduction command are in
[`phase-d-batching/RESULTS.md`](experiment-results/phase-d-batching/RESULTS.md).

A paired worker-count comparison on this MLP found no throughput gain from
two or four workers while ONNX session calls remain serialized: median
goodput was 2,000.229, 1,999.742, and 1,995.715 requests/s for one, two, and
four workers. The lower p95/p99 medians with extra workers were inconsistent
across pairs, so one worker remains the supported setting for this model and
workload. The configuration, paired ranges, metadata, and reproduction command
are in
[`phase-d-worker-scaling/RESULTS.md`](experiment-results/phase-d-worker-scaling/RESULTS.md).

A direct backend profile on the same MLP measured input packing at a median
0.025 us per call, the ONNX Runtime call at 4.980 us, and output
validation/scattering at 0.110 us across five runs. One run was substantially
slower, so these isolated microsecond values are not a stable latency claim.
Concurrent HTTP comparisons report longer backend-stage means under load; the
direct profile is not comparable to those server timings. The visible C++ path
creates six explicit `std::vector` backing buffers for each batch-size-one
call; ONNX Runtime's internal allocations are not included in that count. The
current measurements do not justify buffer reuse for this small model. Raw
samples and the profile command are in
[`phase-d-backend-profile/RESULTS.md`](experiment-results/phase-d-backend-profile/RESULTS.md).

The completion-registry profile found that `record_pending()` grows from a
median mean of 54 ns with no retained terminal results to 1.87 us at the
runtime's 4,096-record capacity. The current search through terminal order
scales with retained entries and runs under the registry mutex. This identifies
a focused optimization candidate; it is a method-level profile, not an
end-to-end throughput claim. Raw samples and reproduction details are in
[`phase-d-registry-profile/RESULTS.md`](experiment-results/phase-d-registry-profile/RESULTS.md).

## Technology stack

| Technology | Role | Why it matters here |
| --- | --- | --- |
| C++20 | Server, runtime, backend, and load generator | Precise ownership, concurrency, and low-level timing control. |
| CMake + Ninja | Configure and build | Reproducible Debug, Release, ASan, and TSan workflows. |
| ONNX Runtime 1.20.1 | CPU inference backend | Real model execution behind the backend boundary. |
| GoogleTest | C++ tests | Exercises lifecycle, queues, runtime, HTTP, and load-generator behavior. |
| Python 3 | Runner, plotting, and dependency validation | Small standard-library tools preserve experiment artifacts. |
| Linux tools | Bash, `wget`, `sha256sum`, CTest | Supports dependency setup and native validation. |

## Design decisions and tradeoffs

| Decision | Benefit | Tradeoff |
| --- | --- | --- |
| Bounded queues | Backpressure is explicit and memory growth is bounded. | Requests can be rejected or become terminal queue-full failures under pressure. |
| Dynamic batching | Compatible requests can share one backend call. | Waiting for a batch can increase completion latency; archived runs lack batch composition, while new CSVs export actual batch size. |
| Separate dispatch queue | Decouples batch formation from worker execution. | Adds another bounded queue and another overload boundary. |
| Worker pool with one shared backend | Avoids duplicate model/session ownership and keeps scheduling separate from inference. | Backend concurrency must be safe; ONNX calls are currently serialized by a backend mutex, so extra inference workers do not run ONNX session calls in parallel. |
| Backend abstraction | Synthetic and ONNX behavior can use the same serving path. | Synthetic work is not evidence of model performance. |
| Separate open-loop generator | Preserves independently scheduled arrivals for overload and tail-latency studies. | Client scheduling and transport still contribute to observed measurements. |
| Closed-loop mode | Makes completion-coupled behavior explicit for coordinated-omission study. | Its effective offered rate changes with latency and cannot be rate-matched by the existing mode. |
| Completion polling | Makes asynchronous server completion observable through a small HTTP API. | Polling and connection setup/teardown add overhead and detection delay. |
| Single-machine scope | Keeps experiments reproducible and inspectable. | Results do not model distributed networking, orchestration, or multi-node capacity. |

## Limitations

- The project targets CPU inference on one machine; there is no GPU backend,
  distributed serving, model repository, autoscaling, or production
  orchestration.
- Archived Phase 10 CSV and metadata artifacts do not export actual batch sizes
  or server stage timings, so those historical results cannot prove which batch
  sizes formed or isolate server time.
- New request CSVs include per-request batch size and server queue, batch,
  dispatch, and execution intervals. They still do not provide server CPU
  utilization or an independently sampled server-side throughput counter.
- Terminal completion records are retained for at most 4,096 results or five
  minutes. A client polling after eviction receives HTTP 404 and records
  `completion_result_missing`; clients must not interpret this as successful
  inference or as a server-side inference failure. A server restart also
  clears the in-memory completion registry.
- HTTP connection setup/teardown and completion polling contribute to latency.
- Dispatch lag measures client callback-dispatch delay. In current CSVs,
  `actual_send_ms` remains the compatibility alias for callback start.
  `socket_send_ms` records the first POST send syscall attempt after DNS and
  connect; it does not prove the server received the request.
- Phase 10.3 observed higher latency/dispatch-lag variability at high rates but
  did not establish a clear throughput plateau or definitive saturation point.
- Phase 10.4 is a mechanism-level coordinated-omission comparison, not a
  rate-matched causal quantification.
- System-wide `perf` sampling was unavailable in the environment because of
  `perf_event_paranoid=4`. Phase D instead added direct in-code stage timing
  and a completion-registry method profile; these are focused profiles, not a
  system-wide CPU or allocator profile.
- Phase 10 measurements use three repetitions; Phase D comparisons use five
  paired repetitions except the three-run baseline. Runs are short, share one
  host between client and server, and remain sensitive to machine load,
  scheduler timing, model choice, and runtime configuration.

## Roadmap

| Status | Scope |
| --- | --- |
| Completed | Serving-systems prototype: request lifecycle, bounded admission/dispatch, dynamic batching, ONNX Runtime CPU, HTTP completion polling, and open-/closed-loop load generation. |
| Completed | Phase D performance evidence: frozen non-Identity MLP baseline, repeated polling/batching/worker comparisons, and focused backend and completion-registry profiles with raw artifacts. Results include one supported client-visible polling-tail improvement; batching and worker scaling showed no gain for this fixture. |
| Completed | Phase E inspectable results: batch and server-stage summaries, client/server timing separation, run provenance, consistency checks, retained failed-run artifacts, and an aggregate `/metrics` endpoint. |
| In progress | Phase F correctness safeguards: full-suite ASan CI, server-test TSan CI, direct transport and worker-configuration coverage, summary outcome reconciliation, and regression coverage for malformed input, queue pressure, backend failures, timeouts, and shutdown draining. CI sanitizer results will be recorded after the workflows run. |
| Deferred | Persistent HTTP connection reuse is documented but not benchmarked because the current server would pin one of its four HTTP workers while a client waits between polls. Broader models, backends, and workload/hardware combinations remain future work. |
| Out of scope | Distributed serving, orchestration, autoscaling, and production deployment features. |

## AI disclosure

AI assistance was used extensively throughout InferServe to accelerate implementation, debugging, documentation, and development workflows. AI was used to assist with planning and breaking down development phases, exploring architectural approaches and design decisions, identifying test cases and edge cases, and accelerating implementation and troubleshooting. However, project direction, development decisions, reviewing generated changes, validating implementation behavior, evaluating test results, verifying benchmark artifacts, and assessing conclusions were handled by me. AI served as a productivity tool to accelerate the development process, not as a substitute for my own review, judgment, or understanding of the system.

<div align="center">

<br />

**InferServe** · systems engineering for measurable inference serving

</div>
