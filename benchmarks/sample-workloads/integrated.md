# Integrated workload qualification

The qualification runner reshapes existing deterministic CPU and I/O
ledgers. It preserves useful work, class assignment and relative
deadlines. Each native adapter still checks its own payload and
transition invariants. Choose steady, burst, ramp-up, ramp-down,
periodic, phase-transition or overload geometry.

```sh
bin=/tmp/sched-flow-cpu/sched-flow-cpu-workloads
digest=$(sha256sum "$bin" | cut -d' ' -f1)
python3 -B benchmarks/sample-workloads/integrated_run.py "$bin" \
  --binary-sha256 "$digest" --workload mixed-cpu \
  --profile phase-transition --out /tmp/phase-transition-qualification
```

`mixed-cpu` exercises the existing TS and VES replay.
`file-transform` exercises the runtime FILE read/transform/write/close
graph. `tcp-stream` uses the ordinary loopback 16 KiB multishot receive
fixture. Use the existing I/O executable for the latter two cases.
`dag` uses the `sched-flow-integrated-dag` target. Each accepted flow
runs two TS nodes that write disjoint input ranges, followed by a VES
affine transform that depends on both writes. The fixture checks all
three node outcomes and every output against an independent seeded
reference. An independent producer offers flows from a separate
physical core.

The same DAG executable accepts `owned WORKER_CPUS BRANCH_STEPS` after
the driver and producer CPU arguments. This runs the CPU branches on
runtime-owned workers pinned to distinct cores. Include the driver CPU
in the worker list. This mode uses Observe admission. Each TS branch
validates its dependent-load result
before writing its half of the VES input. The fixture reports process
CPU time for the fixed offer schedule and drain, and measures the time
both branches spend in their load loops.

For local scheduling comparisons, append `asymmetric`, `cpu-only`, or
`cpu-file` to the owned arguments. Each shape links only the right branch
to the transform. The left branch remains independently runnable. The
asymmetric shape runs TS branches and a VES transform. The CPU-only shape
uses a TS transform. The CPU/file shape reads the right half through native
FILE I/O and records CPU/device overlap for a single-graph ledger. Use one
worker CPU to exercise constrained CPU execution.

The `independent-file` shape reads the right half through FILE I/O while
the transform depends on the left CPU branch. It exercises whether the
dispatcher can overlap an independent native transfer with CPU work.
Append `--reverse-ids` after the shape to reverse the graph's node
identifiers. The branch work, dependencies, and payload checks stay the
same. Use `--trace-successor` with a single-graph ledger to report the
interval from the last required predecessor's terminal event to successor
dispatch. A missing trace endpoint is reported as null. Use ordinary
runs for makespan and CPU measurements.

`rpc` uses that same I/O executable with a 64-byte request and a
64-byte response. A hosted TS worker allocates a slab response,
transforms and frees it, and returns the response bytes for
`send_all`. An independent client reader verifies each response and
timestamps it on arrival. The integrated ledger uses the client
response as completion. `vector-service` uses 16 KiB
requests and responses. It converts the incoming bytes into retained
float buffers, runs the runtime's registered VES affine kernel, and
returns and verifies the transformed bytes. Use `--receive-pause-ns`
with this workload to exercise the network, vector processing, and
backpressure path. The native receipt includes completed partial
sends and retries blocked on the TCP send buffer.

`mixed-service` sends 64-byte TS requests and 16 KiB VES requests
over one ordered loopback connection. The offer ID determines the
frame size and service class; the receiver verifies byte totals
across mixed-size stream chunks and checks each class's output.
TS deadlines are one quarter of the VES deadline. Shared connection
ordering can contribute to the TS waiting time.

Each class retains the full scheduled offer denominator. Arrivals
the producer never attempts and completions beyond the cutoff count
as deadline misses. Reported latencies begin at the scheduled arrival,
so they include producer delay. Median and maximum latency describe
completed samples alongside the counts of outstanding and missed work.
The overload shape requests a higher arrival rate. Actual overload is
checked through the observed offered and completed counts.

Use the DAG executable with `--workload overloaded-service --profile
overload` to combine bounded flow admission with cancellation and
extent reclaim. Every fourth offered graph carries an already-requested
stop token. Accepted canceled graphs must retire without executing
their task nodes. A parallel allocator activity frees, advises and
reuses a touched 128 KiB extent while offers are in flight. Qualification
requires completed useful work, explicit runtime admission rejections,
cancellation completions, and verified residency loss and reuse.

`in-memory-analytics` sizes the mixed TS/VES input using the
foreground CPU's detected last-level cache and selects the existing
above-LLC replay. The evidence records both the input bytes and LLC
capacity. A larger footprint establishes the working-set geometry.
It leaves the fraction of DRAM-served accesses unmeasured.
