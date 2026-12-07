# Raw system allocation baseline fixture

This standalone development fixture exercises `std::malloc`/`std::free`, not
scheduler operations or the fixed/adaptive allocators. One thread allocates a
fixed-size batch, touches each first byte, and frees that batch on the same
thread. It records total elapsed time, not individual latency. The dimensions
are size (16–131072 bytes), batch (1–4096), and rounds (1–10000); the live
batch is limited to 64 MiB. All other dimensions are fixed in the report.

Build and run with CMake 4.4 and a C++23 compiler, using a fresh build tree:

```sh
cmake -S benchmarks/memory -B /tmp/sched-flow-memory -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/sched-flow-memory --parallel 4
python3 benchmarks/memory/capture.py /tmp/sched-flow-memory/sched-flow-memory \
  --revision "$(git rev-parse HEAD)" \
  --build-description 'record compiler version, flags, allocator version and linking'
```

The capture includes the executable SHA-256, operator-supplied source revision
and build description, workload dimensions, kernel, machine, affinity, and raw
result. The revision and build description are assertions by the operator, not
independently verified build provenance. Preserve the binary and build records
with the capture. Allocator interposition, preloads, and compiler flags can
change the implementation; record them in the description. This fixture has
no warmup, independent repetitions, randomization, environment qualification,
per-operation latency, scheduler workload, or confidence interval. It does not
meet the specification's production measurement protocol or support a release
claim. Run performance measurements exclusively under the approved protocol.

External adapters can be exercised with `--adapter-config dimensions.json
--adapter-id NAME`. The JSON object must provide exactly `size_bytes`,
`producer_consumer`, `remote_free_percent`, `workers`, `lifetime`,
`distribution`, `smt`, `ts_ves`, `vector_isa`, `working_set`, `pressure`,
`load`, and `worker_lifecycle`. Values are nonempty strings or integers.
The adapter reads that object on stdin and returns JSON with exactly
`adapter_id`, `workload`, and `result`; the first two must match the request,
and `result` must be an object. The runner records that result without
interpreting its metrics. This development protocol checks structural identity,
not that an adapter actually performed the declared work or that dimension
values belong to the production matrix. External adapters must validate their
own supported combinations. The executable hash does not identify libraries,
interpreter scripts, or other dependencies loaded by an adapter.
