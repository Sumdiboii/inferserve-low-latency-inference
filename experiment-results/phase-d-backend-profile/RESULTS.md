# Phase D: ONNX backend stage profile

## Method

The Release profile calls the real ONNX backend directly, outside the HTTP
server, to separate backend input packing, the ONNX Runtime call, output
validation/scattering, and total backend-call duration. It uses the frozen
`MatMul -> Relu -> MatMul` MLP fixture with SHA-256
`76704be8c21aea2e5a9f8a9595dfa49d8cc6d4e960187ff4f01f7558bcfcf8c5`, batch
size 1, 128 float inputs, and the backend's fixed 1/1 ONNX thread settings
with sequential execution. Each repetition used 200 warmup calls and 3,000
measured calls. Five repetitions were run sequentially on the same host,
12th Gen Intel Core i5-1235U, 12 logical CPUs, Linux 7.0.0-38-generic, GCC
15.2.0, C++20. Repetition order is not randomized because there is one
condition; observed ranges are run variation, not confidence intervals.

The source revision was `af69a1ed7bb2267824f83b276d7c3f7f5943fddf` before
the profiling changes. The working tree was dirty with the profiler and
instrumentation changes used to collect these samples.

## Results

Values below are medians of the five per-run means. The range is the observed
minimum and maximum of those per-run means.

| Stage | Median mean per call | Run range | Median per-call p50 | Median per-call p95 |
| --- | ---: | ---: | ---: | ---: |
| Input pack | 0.0280 us | 0.0230–0.0404 us | 0.027 us | 0.030 us |
| ONNX Runtime call | 4.8337 us | 4.7359–9.2288 us | 4.742 us | 5.214 us |
| Output validation and scatter | 0.1169 us | 0.1084–0.3017 us | 0.111 us | 0.135 us |
| Total backend call | 4.9927 us | 4.8819–9.5899 us | 4.895 us | 5.386 us |

For this small batch-size-one fixture, the median ONNX Runtime interval
accounted for about 97% of the sum of the three median stage means. Two runs
were substantially slower than the other three, and the host was not pinned;
the run ranges show this machine-load variability. The median per-call p50s
for the ONNX Runtime call varied from 4.679 to 11.522 us across runs. Input
packing and output scattering are small relative to the typical total, but
their sub-microsecond durations are close enough to timing instrumentation
cost that their exact percentages should not be over-read. This profile gives
no reason to prioritize buffer reuse for this workload. The separately
measured total includes mutex wait, setup, and small timing gaps.

The backend explicitly creates six non-empty `std::vector` backing buffers
per batch-size-one call in the visible C++ path: packed input; actual input
shape; the output shape returned by ONNX metadata; actual output shape; the
outer result vector; and the per-request output vector. This is a source-level
count of explicit vector buffers, not a heap-profiler count. It excludes
allocations inside the prebuilt ONNX Runtime library, the `Ort::Value` result
container, and allocator bookkeeping. The profile therefore gives measured
stage time and a bounded code-level allocation inventory, not a complete
allocation flame graph.

## Raw data and reproduction

Each `run-N.csv` contains all 3,000 samples in nanoseconds. Reproduce one run
from the repository root after building the `inferserve_onnx_stage_profile`
target:

```sh
build/release/inferserve_onnx_stage_profile \
  tests/data/mlp_dynamic_batch_128x256x128.onnx 128 200 3000 \
  experiment-results/phase-d-backend-profile/reproduced.csv
```

This direct backend profile isolates the C++ inference path. It does not
measure HTTP, admission, completion polling, or concurrent batch behavior.
