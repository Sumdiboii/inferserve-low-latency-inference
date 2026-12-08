# Phase D: Completion registry admission profile

## Method

The Release benchmark invokes the production `CompletionRegistry::record_pending`
method directly. Each run begins with a chosen number of unexpired terminal
records in a registry whose configured capacity remains 4,096, matching the
server runtime. It then records and removes the same pending request ID for
each sample. The timed interval includes `record_pending`'s lock acquisition,
expiry check, pending-map insertion, and terminal-order lookup; removal of the
pending entry is outside the timed interval. The measured ID does not match a
terminal entry, reproducing the normal monotonically increasing-ID case.

The four conditions were 0, 256, 1,024, and 4,096 live terminal records. Each
condition had 200 warmup and 3,000 measured calls per run, with five
repetitions. Condition order was shuffled within each repetition using seed
20261208. The host was a 12th Gen Intel Core i5-1235U with 12 logical CPUs,
Linux 7.0.0-38-generic, GCC 15.2.0, C++20, Release. It was not CPU-pinned.
The source revision before this benchmark was
`cbd3df18b1a0bfe44d3ff5535980c6888ce4ab78`; the profiling harness was an
uncommitted working-tree change during measurement.

## Results

The table reports the median of five per-run means, observed range of those
means, and medians of each run's per-call p50 and p95.

| Live terminal records | Median mean | Run-mean range | Median p50 | Median p95 |
| ---: | ---: | ---: | ---: | ---: |
| 0 | 53.6 ns | 52.1–57.3 ns | 52 ns | 58 ns |
| 256 | 155.7 ns | 153.1–520.8 ns | 152 ns | 168 ns |
| 1,024 | 471.8 ns | 452.8–653.7 ns | 480 ns | 498 ns |
| 4,096 | 1,869.9 ns | 1,800.8–2,372.2 ns | 1,810 ns | 2,086 ns |

The measurements rise approximately linearly with the number of live terminal
entries. This matches the implementation: every `record_pending` call scans
`terminal_order_` with `std::find_if` after attempting to erase the request
from the terminal map. The search runs while holding the registry mutex. At
the configured capacity, its median mean was about 1.87 us versus 54 ns with
no terminal records. This is a concrete optimization candidate for sustained
traffic after the registry fills, especially because it extends a critical
section shared by HTTP result lookups and completion recording.

The registry-size effect is clear, but the 256-entry condition had one noisy
run and the host was not pinned. These are microbenchmark timings for the
registry method, not end-to-end request latency or throughput. No registry
implementation change is included in this profile; any proposed index or
alternate expiry structure should be measured against this harness and checked
against the existing reuse, overwrite, expiry, capacity, and concurrency
behavior.

## Raw data and reproduction

`raw.csv` contains all 60,000 measured samples in nanoseconds. Build the
`inferserve_completion_registry_profile` target, then run from the repository
root:

```sh
build/release/inferserve_completion_registry_profile \
  experiment-results/phase-d-registry-profile/reproduced.csv
```
