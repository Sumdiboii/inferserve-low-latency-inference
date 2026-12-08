# Phase D: Connection reuse candidate assessment

## Decision

Do not enable persistent HTTP connections in the current server design. The
existing HTTP workers process one request per accepted socket and close that
socket when the request handler returns. A keep-alive handler would retain a
worker between a client's completion polls. With four HTTP workers, a small
number of inference clients waiting on persistent sockets could occupy the
same workers needed to admit new requests. That changes server admission
capacity, so an apparent client latency change would not isolate connection
setup costs.

This is an architecture-based deferral, not a measured keep-alive comparison.
No persistent-connection candidate was implemented or benchmarked. The
comparison should be revisited after the HTTP layer can leave idle connections
without holding a client worker, and should then use the same real-model
arrival schedule and report client-observed latency, poll and connection
counts, server/client CPU, failures, and server pipeline-stage timings.

## Measured close-per-request reference

The existing five-pair real-MLP polling experiment provides the closest
measured reference. Each 1 ms and 10 ms condition completed 5,000 measured
requests with no failures or undispatched arrivals. Across those runs, the
median was 1.095 and 1.089 completion polls per dispatched inference, and
2.095 and 2.089 established TCP connections per dispatched inference,
respectively. The connections include one `/infer` admission exchange and
the completion-poll exchanges. Client-observed p95 was 2.822 ms at 1 ms
polling and 10.657 ms at 10 ms; server execution means were 0.077 ms and
0.067 ms. These values show the current connection overhead and polling
behavior, but do not quantify how much a persistent candidate would save.

The source measurements and reproduction command are in
[`../phase-d-poll-interval/RESULTS.md`](../phase-d-poll-interval/RESULTS.md).

## Scope and follow-up

This assessment does not claim a latency or throughput improvement. A fair
candidate comparison requires a server connection model that does not reserve
one of the four HTTP workers while waiting for the next request on an idle
socket. Once that prerequisite exists, randomize baseline and candidate order
across the predeclared repetitions and keep the model, workload, worker count,
polling interval, and ONNX settings fixed.
