# Release Validation: Open-Loop versus Closed-Loop at 1 ms Delay

## Purpose and method

This Release-build rerun checks whether the earlier open-loop/closed-loop
contrast persists outside the Debug build. It repeats the same workload
conditions: ONNX Runtime CPU with
`tests/data/identity_dynamic_batch_2.onnx`, maximum batch size 8, 1 ms maximum
batch delay, HTTP transport, 1,100 requests per run, 100 warmups, and 1,000
measured requests. Open-loop targets 500 requests/sec; closed-loop has one
outstanding request and no fixed offered rate. Each condition ran three times.
Server instances were started and stopped sequentially.

The Release binaries were built from source revision `7142f6b` with GCC 15.2.0
and C++20 on Linux, using the `build/release-validation` CMake build directory.
The host reported a 12th Gen Intel Core i5-1235U and 12 logical CPUs. Individual
CSV metadata records load-generator conditions and host information, but does
not yet record the server model/configuration or source revision; those are
stated here from the run procedure and build state.

The Release build used:

```sh
cmake -S . -B build/release-validation -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/release-validation -j2
```

The checked-in configuration
[`phase-10-release-1ms-open-vs-closed.json`](../../experiments/phase-10-release-1ms-open-vs-closed.json)
records the two workload definitions. The runner does not start the server;
for this dataset the server was started for one condition at a time, and the
runner was invoked for a temporary one-entry slice of that configuration. The
server used ports 18400 and 18401 respectively and was stopped between
conditions. The temporary orchestration was not preserved as a reusable
script, so this report and the raw CSVs are the authoritative record of the
completed run rather than a claim that the checked-in two-entry config alone
recreates the sequential server lifecycle.

## Results

The table gives the median of each run-level metric across three repetitions;
parentheses show the minimum and maximum of those three run-level values.
Latency percentiles use the runner's nearest-rank calculation. Throughput is
the runner's generator-observed completed-request estimate, not a server-side
counter.

| Workload | p50 latency (ms) | p95 latency (ms) | p99 latency (ms) | Throughput (req/s) | Median dispatch lag (ms), run range |
|---|---:|---:|---:|---:|---:|
| Open-loop, 500 RPS | 499.207 (425.576–542.328) | 845.057 (710.516–956.514) | 876.944 (736.503–991.529) | 346.483 (333.929–365.355) | 488.231 (415.273–531.489) |
| Closed-loop | 11.003 (10.779–11.046) | 11.923 (11.872–12.005) | 12.404 (12.268–12.409) | 89.775 (89.703–91.643) | 0 |

All six runs completed with 1,000 successful measured requests and no measured
failures. Open-loop formed batches of sizes 1–4 across the three repetitions:
13, 4, 39, and 2,944 measured requests respectively. Closed-loop formed 3,000
batches of size 1.

Pooled mean server-stage intervals were:

| Workload | Admission queue (ms) | Batch formation (ms) | Dispatch queue (ms) | Backend execution (ms) |
|---|---:|---:|---:|---:|
| Open-loop | 0.037 | 1.021 | 0.071 | 0.070 |
| Closed-loop | 0.059 | 1.103 | 0.068 | 0.049 |

## Interpretation and limitations

The Release run reproduces the same central warning as the Debug run: client
dispatch lag is hundreds of milliseconds in open-loop, while measured server
queue waits and backend execution are each far below one millisecond on
average. This is evidence that the current four-callback HTTP load generator
limits this workload before requests reach the server callback; it is not
evidence that the server itself is saturated at roughly 346 requests/sec.

The closed-loop result is also consistent with the 10 ms completion-polling
interval: client-observed latency is around 11 ms and throughput around 90
requests/sec. This is a measurement-path effect, not a server capacity result.
Server-stage timings do not include HTTP handling, client scheduling, or
completion polling.

Open-loop results vary substantially across just three repetitions: p50
latency spans about 117 ms and throughput spans about 31 requests/sec. The
median and range are reported as observed; they should not be turned into a
stable capacity estimate or treated as a precise causal comparison. Further
capacity claims require a load generator that can sustain the intended arrival
schedule independently of waiting for completions, plus more repetitions and
documented host-load controls.
