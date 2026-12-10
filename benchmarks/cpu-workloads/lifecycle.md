# Scheduler lifecycle microbenchmarks

Build `sched-flow-lifecycle` with the installed-package CPU workload
project. The microbenchmark exercises the same deterministic work across
execution and composition paths.

| Path | Timed operations |
|---|---|
| `direct` | Batched useful work, iteration, and checksum folding |
| `inline` | Sender composition, connect, start, useful work, and receiver delivery |
| `caller` | Connect and submit to the manual execution context, caller-driven dispatch, useful work, and receiver delivery |
| `cross-thread` | Connect and submit to the run loop, worker dispatch, useful work, and blocking completion delivery |
| `dependency-chain` | Two dependent sender continuations dividing the iteration count |
| `fan-in` | Join a partial result and a remaining-iterations sender before completing the work |
| `bulk` | Two serial indices of the default inline bulk sender, each executing part of the recurrence |
| `cancel-queued` | Submit a caller-driven schedule operation, request stop before dispatch, and verify stopped completion with zero useful iterations |
| `managed-ts` | Runtime-owned task scheduler publication, scalar continuation, and blocking receiver completion |
| `managed-ves` | Runtime-owned vector scheduler publication and the same scalar continuation, with blocking receiver completion |
| `flow-ts` | Submit a runtime-owned graph with one scalar task and wait for terminal delivery |
| `flow-ves` | Submit a runtime-owned graph with one registered affine node and wait for terminal delivery |

Calibrate on the executing host before freezing the measurement inputs.
Each line gives an iteration count and the observed process CPU time for
its calibration batch. Use separate processes for evaluation and keep each
calibrated iteration count fixed across matched paths. Calibration results
do not enter evaluation.

```sh
bin=/path/to/sched-flow-lifecycle
for target in 0 100 1000 10000 100000 1000000; do
  "$bin" calibrate "$target"
done

# Supply an iteration count from the corresponding calibration row.
for path in direct inline caller cross-thread dependency-chain fan-in bulk; do
  "$bin" "$path" 10000 "$iterations"
done
"$bin" cancel-queued 10000 0
for path in managed-ts managed-ves; do
  "$bin" "$path" 10000 "$iterations"
done
SCHED_FLOW_LIFECYCLE_BINARY="$bin" python3 -B -m unittest discover \
  -s benchmarks -p test_lifecycle.py
```

Wall and process CPU data are measured across the batch and reported in
nanoseconds. Process CPU time includes the submitting thread and worker,
where present. Divide by verified completion count for per-operation costs.
Use a matched direct batch as a proxy for useful CPU cost when estimating
scheduling efficiency. That estimate includes batch bookkeeping and can
exceed one within measurement noise. A single batch is one observation.
Tiny tasks are measured without per-operation timers, so these rows carry
no latency percentiles. Process-wide counters collected around the external
command also include setup, serialization and the untimed checksum
reference. Keep these scopes separate when comparing measurements.

The managed paths require local runtime support and exit 77 when the
provider is unavailable. They run the same scalar useful work on their
respective scheduler lanes. A transient busy result is counted and retried
within a bounded interval. Timing includes busy retry cost, and only
successful checksum-verified completions count as useful work. Use native
replay traces to inspect registered vector-kernel execution.

The graph paths use `runtime::try_submit` and depth-one completion pacing.
For `flow-ves`, `ITERATIONS` is the affine element count. A separate
`--trace` run on either graph path returns up to 1024 pairs of native
observation intervals in nanoseconds. Each pair is CPU execution end to node
terminal, then first submission attempt to receiver delivery. The trace run
also records process CPU during a 250 ms idle interval before submission.
Trace draining changes the measured workload. Use ordinary runs for
throughput and CPU per completion, and trace runs for handoff intervals.

## Managed TS and VES diagnostic traces

The existing CPU replay runs managed TS and VES offers. Analyze a mixed
ledger and its matching replay receipt with the diagnostic adapter.

```sh
python3 -B benchmarks/cpu-workloads/lifecycle_trace.py ledger.json capture.json
```

The adapter checks the ledger digest and reruns the native trace validator.
It reports per-class flow intervals and individual segment intervals.
Retirement is represented by the runtime's memory-release timestamp.
Queue insertion and removal are unavailable because the current trace
does not identify them separately. Missing endpoints remain explicit.
The output includes the original capture quality verdict and both input
digests. Stage distributions describe only the captured diagnostic run.

## Registered affine kernel ladder

Use `calibrate-affine TARGET_NS` for the nonempty 100 ns through 1 ms
targets. It brackets candidate buffer lengths on the direct affine path,
records the actual measured CPU time, and reports the chosen element
count in `iterations`. Use that frozen count for each matched arm.

```sh
"$bin" calibrate-affine 10000
for path in affine-direct affine-ts affine-ves; do
  "$bin" "$path" 32 "$elements"
done
```

All three arms repeatedly perform the same binary32 `x + 1` transform
using alternating buffers. The TS path schedules the reference transform
on the managed task scheduler. The VES path dispatches the registered
AVX2 affine kernel with the same leased ranges and validates the whole
output, including a partial SIMD tail. Reported costs include dispatch
or scheduling and any observed busy retries. Calibration records describe
direct-path useful work and are kept separate from evaluation. The empty
task uses the scalar recurrence ladder with zero iterations.

## Paired lifecycle execution

The paired runner calibrates the direct reference, freezes the selected
iteration count and six execution orders, and qualifies all three paths
with a seed reserved for qualification. Each evaluation slot uses a
fresh seed and fresh processes. Every block contains one TS or other
fixed arm, one candidate, and a direct reference. Use a repetition count
that is a multiple of six, from 6 to 30. The runner pins each process to
one permitted logical CPU and checks its reported CPU at both endpoints.
Set the optional design field `cpu` to choose that CPU. It defaults to
the lowest permitted logical CPU. Managed workers and submitters share it.

```json
{
  "schema_version": 1,
  "binary_sha256": "<lifecycle binary digest>",
  "workload": "affine-f32",
  "fixed": "affine-ts",
  "candidate": "affine-ves",
  "count": 128,
  "target_ns": 100000,
  "repetitions": 12,
  "qualification_seed": 71
}
```

```sh
python3 -B benchmarks/cpu-workloads/lifecycle_pair.py design.json "$bin" \
  --design-sha256 "$design_sha256" --mode measurement --out /path/to/evidence
```

The existing exact paired scorer evaluates completion throughput and
process CPU time per completion. The direct batch supplies the useful CPU
proxy for each arm's scheduling efficiency. The receipt preserves any
undefined proxy due to timer resolution and retains raw checksums, timing
and retry evidence.

Use the same pinned design with a separate output directory for diagnostics.
Both backends repeat the verified qualification workload and retain raw
artifacts and SHA-256 digests. Statistical evaluation stays `NOT_RUN`.
Pass the measured run's `frozen.json` and digest to profile exactly the
same calibrated work count and placement.

```sh
python3 -B benchmarks/cpu-workloads/lifecycle_pair.py design.json "$bin" \
  --design-sha256 "$design_sha256" --mode diagnostic \
  --profiler "$counter_bin" --profiler-sha256 "$counter_sha256" \
  --out /path/to/counter-evidence
python3 -B benchmarks/cpu-workloads/lifecycle_pair.py design.json "$bin" \
  --design-sha256 "$design_sha256" --mode diagnostic \
  --frozen "$frozen" --frozen-sha256 "$frozen_sha256" \
  --record-event cycles:u --out /path/to/sample-evidence
```

Counters cover the command and inherited threads, including setup,
verification and teardown. The affine workload reports counters per
verified completion with that full-process scope. The scalar workload
also executes an untimed recurrence oracle and leaves normalization
unavailable. The cycle samples include setup and verification too.
