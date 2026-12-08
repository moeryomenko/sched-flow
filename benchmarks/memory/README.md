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
  --expected-sha256 "$(sha256sum /tmp/sched-flow-memory/sched-flow-memory | cut -d' ' -f1)" \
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

External adapters use `--adapter-config dimensions.json --adapter-id NAME`.
The executable receives the JSON object on stdin and returns exactly
`adapter_id`, `workload`, and `result`; the first two must match the request,
and `result` must be an object. Both adapter types require an independently
selected `--expected-sha256` matching the executable before and after the run.
The hash and expected identity are recorded. The operator must independently
establish that this hash identifies the intended adapter: the raw mode labels
the executable as system malloc based on that assertion, not binary inspection.

External configurations require exactly these fields and values:

| Field | Values |
| --- | --- |
| `workload_kind` | `raw`, `scheduler` |
| `size_bytes` | integer at least 16, including large extents above 131072 |
| `producer_consumer` | `1:1`, `N:1`, `1:N`, `N:N` |
| `remote_free_percent` | integer 0, 25, 50, 75, 100 |
| `workers` | integer 1, 2, 4, 8, 16, 32 |
| `lifetime` | `fixed`, `mixed`, `heavy-tailed` |
| `distribution` | `uniform`, `bimodal`, `skewed` |
| `smt` | `one-sibling`, `both-siblings` |
| `ts_ves` | `100:0`, `75:25`, `50:50`, `25:75`, `0:100`, `not-applicable` |
| `vector_isa` | `AVX2`, `AVX-512`, `not-applicable` |
| `working_set` | `L1`, `L2`, `LLC`, `DRAM` |
| `pressure` | `normal`, `constrained`, `reclaim-active` |
| `load` | `continuous`, `periodic`, `burst-idle` |
| `worker_lifecycle` | `stable`, `repeated-retirement` |

Raw workloads use `not-applicable` for TS/VES and vector ISA. Scheduler
workloads specify both, including an ISA for an all-TS mix. This is a capture
schema convention; it does not assert that every TS workload uses vectors.
The one-worker case requires `1:1`, zero remote frees and one sibling. This
assumes the worker count includes every allocating and freeing worker; adapters
with auxiliary producer or consumer threads must account for them separately
and cannot represent that topology as one worker in this schema.

The executable hash does not identify loaded libraries, interpreter scripts,
allocator interposition, compiler flags, source revision, or the execution
environment. Build provenance, adapter behavior, declared dimensions, and
metric validity require independent evidence. The runner does not interpret
external metrics or verify the adapter's claims. The fixed raw fixture has its
own explicitly documented dimensions and does not accept matrix configurations.

## Hosted scheduler smoke fixture

This opt-in installed-package consumer alternates TS and VES schedules using
`spawn_future` and the same explicit resource environment in both modes. It
waits for each operation before submitting the next, retries scheduler busy
and queue-full errors up to 1000 times, and fails if a future does not complete.
`fixed` fails if the fixed resource is unavailable. Counts distinguish completed
operations, scheduler attempts and rejections. `operations_ns` includes waiting
and retries; `total_ns` also includes pool shutdown and scope joining. The queue
capacity is 1024. This serial development fixture is not a saturation test and
its timing is not a qualified performance result.

```sh
cmake -S benchmarks/memory -B /tmp/memory-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DSCHED_FLOW_MEMORY_SCHEDULER_BENCH=ON \
  -DCMAKE_PREFIX_PATH=/path/to/installed/sched-flow
cmake --build /tmp/memory-bench --parallel 4
sha256sum /tmp/memory-bench/sched-flow-memory-scheduler
/tmp/memory-bench/sched-flow-memory-scheduler system 2 100
/tmp/memory-bench/sched-flow-memory-scheduler fixed 2 100
```

Record the binary hash, source revision, compiler, flags, package build and
host details alongside output. This CLI is not the JSON capture adapter above.
It does not establish ISA, SMT placement, pressure, working set, latency
percentiles, randomized repetitions, confidence intervals, or release gates.

## Open-loop development fixture

The optional mode offers alternating TS and VES schedules on independent
steady-clock deadlines, without waiting for earlier results or retrying
rejections. For example:

```sh
/tmp/memory-bench/sched-flow-memory-scheduler open-loop system 2 100 100 1000
```

Arguments are resource, workers (1–32), offers (2–10000), period in
microseconds (1–100000), and drain timeout in milliseconds (1–10000). The
span from first to last scheduled offer is capped at 10 seconds. Each offer
uses the same `spawn_future` resource path as the smoke fixture. A late
generator offers immediately; it does not skip or shift later deadlines.

Output is NDJSON: one summary followed by one record per offer. Scheduled and
completion timestamps are nanosecond offsets from the same monotonic epoch.
The attempt timestamp is taken immediately before `spawn_future`. Completion
is delivery to the future receiver, so subtracting scheduled time
includes generator lateness and may include delivery delay for a future that
completed before its receiver was attached. Outcomes are value, stopped,
busy, full, or error; no rejected offer is retried. A scope preparation error
is reported as error. The drain timeout marks the run invalid and initiates
pool shutdown; joining the pool is not itself time bounded. An error, timeout,
or incomplete scope causes a nonzero exit. Connected future operations are
retained until shutdown, increasing live memory and possibly causing allocator
fallback. A pending outcome after join has no meaningful completion timestamp. These data do not establish
saturation or qualify a release measurement.

Timed open-loop traces append `warmup_ms measurement_ms` to the existing
command. Warmup is 0–10000 ms and measurement is 1–30000 ms. The offer
count must equal the ceiling of `(warmup_ms + measurement_ms) * 1000 /
period_us`, remain within 2–10000, and include at least one measured offer.
For example, `open-loop system 2 10000 4000 1000 10000 30000` schedules
the specified 10-second warmup and 30-second measurement. This example is
not a qualified run. The generator waits until the measurement cutoff before
starting its drain timeout. Scheduling remains anchored to the initial epoch,
even if the producer falls behind.

The importer assigns offers to phases by scheduled time. It validates every
outcome, excludes warmup offers from measured latency and counts, includes
measured completions after cutoff in latency, and counts only measured offers
completed before cutoff for throughput. The throughput denominator is the
exact measurement interval. Warmup work can remain active during measurement.
Legacy traces retain their original offer-window interpretation.

## Local adaptive comparison

The local fixture adds an explicit `adaptive` mode. It binds the profile's
worker resources to the hosted pool and uses its shared resource for future
allocation. Adaptive credit and return diagnostics are written to stderr as
a single JSON record after the drained operations have been destroyed.
System and fixed traces retain their existing formats. The pressure
fixture accepts the same modes and an optional duration. With a duration,
it reuses one allocator instance across validated allocation, purge, refill
and release cycles.

Build both fixtures against the exact installed candidate with
`SCHED_FLOW_MEMORY_SCHEDULER_BENCH=ON` and
`SCHED_FLOW_MEMORY_PRESSURE_BENCH=ON`. Save the source revision, candidate
manifest hash, compiler, flags and installed package identity in the
provenance file. Run the comparison on the current host without overlapping
builds or other benchmark processes.

```sh
python3 benchmarks/memory/local_adaptive.py \
  --scheduler /tmp/memory-bench/sched-flow-memory-scheduler \
  --pressure /tmp/memory-bench/sched-flow-memory-pressure \
  --provenance /tmp/memory-build.txt --output /tmp/memory-local-results
python3 benchmarks/memory/local_adaptive.py \
  --replay /tmp/memory-local-results > /tmp/memory-local-replayed.json
```

By default the comparison runs 15 counterbalanced triplets, with 10 seconds
of warmup and 30 seconds of measurement per profile. It retains each raw
trace, checks allocation provenance and adaptive credit accounting, and
reports bootstrap intervals over independent runs and paired effects over
triplets. Throughput counts successful measured offers that complete within
the measurement window. Latency includes measured offers that complete
during drain. It then verifies pressure for each profile and runs adaptive
reclamation for at least 30 minutes. Use the separate saturated SMT fixture
for measurements requiring continuously runnable work. Its
`allocation-adaptive-local` workload uses the same allocation payload as
the system and fixed allocation workloads and adds adaptive credit diagnostics.
These local results do not replace release qualification evidence.

## Staged capacity experiments

`capacity_plan.py` generates 33 development cases from the effective
CPU topology. It varies worker count, remote-free fraction, class mix,
object size, lifetime, placement, and phase transitions in separate
stages. The worker-count stage goes up to 32 workers and declares
oversubscription when it reuses a permitted logical CPU. Each case
records the maximum live payload implied by its geometry. A missing
verified placement is explicit. Generated cases remain `NOT_RUN`
until a native fixture supplies receipts.

```sh
python3 -B benchmarks/memory/capacity_plan.py --seed 51200 > "$plan"
```

For a measured interval, each active slot generation with eligible
allocation demand contributes its satisfied bytes divided by its
eligible bytes to the Jain index. Failed eligible requests remain
in the denominator. The audit excludes inactive and zero-demand
slots and reports an unavailable index for either no eligible demand
or all-zero satisfaction. This metric describes allocation service.
Controller grant fairness requires the separate requested and granted
credit populations.

The installed-package scheduler option also builds
`sched-flow-memory-capacity` on Linux. For a qualification smoke, use
two permitted worker CPUs and run both policies:

```sh
cmake --build "$build" --target sched-flow-memory-capacity --parallel 2
for policy in fixed adaptive; do
  flock /tmp/sched-flow-performance.lock "$build/sched-flow-memory-capacity" \
    "$policy" 2 256 100 100 50 mixed "$worker_cpus"
done
```

The parameters are policy, worker count, object bytes, batches,
remote-free percent, VES allocation-tag percent, batch pattern, and
a comma-separated CPU list. The fixture checks payload endpoints and
balances successful allocations against frees. The adaptive arm reports
sampled credit occupancy and separates pending returns at retirement
from the final state after bounded cleanup. The VES percentage labels
allocation requests. The current fixture compares worker allocator
resources directly. The short profile frees every object in its issuing
round. The mixed and heavy-tailed profiles retain selected objects for
up to two and seven rounds respectively. The audit checks the retained
payload at release and validates cross-round frees against the case.

Use `capacity_run.py` to qualify a selected plan case or run its
fixed-versus-adaptive comparison. Record the plan and binary digests
before execution.

```sh
python3 -B benchmarks/memory/capacity_run.py "$plan" "$binary" \
  --case "$case" --plan-sha256 "$plan_pin" --binary-sha256 "$binary_pin" \
  --mode measurement --batches 100 --repetitions 8 --out "$evidence"
```

Qualification and evaluation use separate seeds. The paired evaluator
checks planned demand, class mix, remote frees, CPU placement, sampled
capacity and retirement before computing throughput and allocation
failure fractions. The capture also reports per-owner demand
satisfaction. The adaptive arm samples credit and explicitly advances
its controller once per batch, so elapsed time includes that control
activity.

The budget-reduction and budget-recovery cases change the adaptive
target at the midpoint. The fixed reference retains its initial
budget. The reduced target is one quarter of the case's original
ceiling. Credit receipts record the target, sampled commitment,
cache occupancy, pending returns and debt in every round. The audit
checks the original hard ceiling and reports sustained sampled debt
clearance, expansion and direction changes across the measured rounds.

The worker-retirement case retires the last owner at the midpoint. The
surviving owners continue against the reduced owner ring. Owner zero
checks and frees one object retained by the retired owner. This forced
remote free is part of the seeded accounting, including when a single
owner remains. The paired evaluator requires the retirement round and
the late free in both policies.

The runner assigns experiment-local core groups from discovered package
and core IDs. Workers on the same physical core share a group. Missing
IDs are recorded as unknown. Both receipts include the frozen groups,
and the adaptive arm passes them to the existing controller before
binding workers.

Use the optional private controller replay to capture per-owner credit.

```sh
cmake -S benchmarks/memory -B build/memory-credit -G Ninja \
  -DSCHED_FLOW_MEMORY_CREDIT_DIAGNOSTIC=ON
cmake --build build/memory-credit --target sched-flow-memory-credit-diagnostic
ctest --test-dir build/memory-credit -R '^memory-credit-diagnostic$' \
  --output-on-failure --no-tests=error
build/memory-credit/sched-flow-memory-credit-diagnostic > credit-diagnostic.jsonl
```

Each JSON line records a publication or reconciliation boundary for a
scripted controller epoch, with a slot, generation, committed, cached,
reserved, and pending shrink target for each owner. This replay uses the
production controller and ledger with scripted demand and synthetic core
groups. Its output qualifies as diagnostic evidence for that sequence.

Objects above the worker allocator's 4 KiB limit use the existing shared
scheduler resource in both policies. This profile leaves extents
disabled, so successful large requests reach the system allocator.
Receipts verify the allocation origin and report object counts and
requested bytes for that route. Those bytes are outside the cache
credit ceiling. Cross-thread freers in this profile call the shared
resource directly.

Use `capacity_run.py --mode diagnostic` for detailed allocator statistics.
This mode publishes worker counters and samples live objects at a batch
barrier. Internal fragmentation is usable bytes minus requested bytes
for the same live sample. Remote backlog age is the largest sampled
age after batch frees. The fixed resource reports these metrics as
unavailable. The RSS receipt gives the increase in the process
high-water mark from before allocator setup through cleanup. A zero
increase can occur when the workload stays below an earlier high-water
mark. Diagnostic captures receive no paired performance verdict.
