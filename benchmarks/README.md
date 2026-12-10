# Performance evidence

Inputs: [lab inventory](../docs/platforms/lab-inventory.md) and
`specs/sched_flow.spec.md` §§33 and 35.6 (SHA-256
`54ce8208cb7962ccc5edaa41596fb5bd7d3df36cf0053091bd9ec9449ba56669`).

## Maintained benchmark families

| Family | Active entry points | Disposition and consumers |
|---|---|---|
| Task scheduler | `cpu-workloads/cpu_workloads.py`, `memory/` scheduler fixtures | Keep: open-loop CPU replay feeds producer diagnostics and release evidence; memory fixtures cover resource scheduling and allocation behavior. |
| Vector scheduler | `perf-obs-02/`, `scan.py`, matched VES fixtures | Keep: matched-kernel and release workloads exercise registered vector dispatch. |
| Allocator | `memory/allocator_reference.cpp` and its Python comparison runner | Keep: matched external allocator comparisons and memory regression fixtures. |
| Mixed TS/VES and SMT | `cpu-workloads/producer_matrix.py`, `saturated_smt.cpp` and matrix utilities | Keep: open-loop class accounting and the existing permit-controller workload are distinct coverage. Producer result validation/statistics are merged in `cpu-workloads/producer_statistics.py`. |
| I/O scheduler | `io-workloads/replay.py` and native FILE/TCP adapters | Keep: release and development consumers exercise existing I/O behavior; this task adds no missing I/O functionality. |

Release preflight, its manifest, frozen methodology checks, and their test
fixtures remain active. Historical reports are archived under `archive/`;
their former links are redirected. The unused PERF-OBS-02 cost-model analyzer
and Python FIFO simulator were removed after confirming they had no benchmark
or release consumers. All native workload scenarios, benchmark executable
targets, and release consumers remain. Producer statistics are centralized in
one shared helper.

## Cross-cutting asset disposition

| Disposition | Assets | Consumers and decision |
|---|---|---|
| Keep | All remaining scripts, native fixtures, tests, and runners under `cpu-workloads/`, `io-workloads/`, `memory/`, `pressure-workloads/`, `scan/`, `perf-obs-02/`, `sample-workloads/`, `paired-score/`, `cohort-handoff/`, and `release_successor/`; also top-level `test_*.py`, `scan*.py`, `scan_ledger.py`, `scan_prime.py`, `release_preflight.py`, `release_artifacts.py`, `evaluate.py`, `hardware.py`, and `profiling.py`. | The five family entries above cover workload roles. Release preflight and its tests consume the CPU workload adapter, manifest, shared evaluator, and artifact validation. `tests/runtime/CMakeLists.txt` also builds SMT and saturated-workload fixtures. The existing paired-score, cohort-handoff, and successor tools remain separate; this task does not integrate them into release scoring. |
| Keep | All seven benchmark CMake projects: root tools, CPU workloads, I/O workloads, memory, pressure workloads, scan, and PERF-OBS-02. Their 38 `add_executable` declarations remain. | CMake options preserve optional allocator and scheduler reference targets. Fourteen PERF-OBS-02 CTests remain after removal of its synthetic cost-model test. |
| Merge | Producer pacing and diagnostic on/off replay from `producer_pacing.py` and `producer_overhead.py`. | Both use the matching modes in `producer_matrix.py`, including fixed spacing for custom arrivals. The old scripts had only developer documentation consumers. Native parity checks matched offers, pair order, CPU placement and capture validity. |
| Archive | `calibration-results.md`, `perf-obs-02/REPORT.md`, and `docs/performance/archive/research-results.md` (formerly `research-results.md`). | Archived copies are under `archive/` or `docs/performance/archive/`; documentation links were updated. No executable consumer used the report paths. |
| Remove | `perf-obs-02/model.py`, `perf-obs-02/test_model.py`, `load.py`, and `calibrate.py`; remove the calibration-only method from `test_evaluate.py`. | The PERF-OBS-02 analyzer was consumed only by its README and CTest entry; fixture receipts lacked its cohort/environment envelope. The Python FIFO simulator was consumed only by its calibration command and one synthetic trace-generator test. Neither pipeline used Sched-Flow or had release, CI, CMake-target, or native benchmark consumers. `evaluate.py` remains because native CPU, scan, I/O, memory, and release paths use it. |

The only workflow under `.github/workflows/` is `format.yml`; it runs source
formatting and no benchmark. Documented runnable commands remain in this file,
the family READMEs and runbooks (`cpu-workloads/README.md`,
`io-workloads/README.md`, `memory/README.md`, `pressure-workloads/README.md`,
`perf-obs-02/README.md`, `release-preflight.md`, and `release-successor.md`).
No release manifest, threshold, preflight behavior, CI invocation, or native
workload scenario was removed. The local FIFO simulation was not a sched-flow
workload. The two verified duplicate producer scenarios now have one runner
definition each. The release and development runners use different validation
contracts and remain separate.

## Executable and consumer inventory

The seven benchmark CMake projects contain 38 `add_executable` declarations.
This is a declaration count, not the number of targets in a specific
configuration: loops and explicit options expand conditional reference and
regression targets. The count also includes focused test executables; it does
not mean there are 38 standalone workload scenarios. The declarations and
their consumers are:

| CMake project | Declared targets | Classification and consumer |
|---|---|---|
| `benchmarks/CMakeLists.txt` | `sched-flow-host-probe`, `sched-flow-perf-counter` | Keep: Linux host/counter diagnostics used by developer profiling. |
| `benchmarks/cpu-workloads/CMakeLists.txt` | `sched-flow-cpu-workloads`, `sched-flow-producer-clock-test`, `sched-flow-producer-probe`, `sched-flow-lifecycle`, `sched-flow-memory-hierarchy`, `sched-flow-queue-contention`, `sched-flow-scheduler-contention`, `sched-flow-smt-replay`, `sched-flow-integrated-dag`, `sched-flow-scheduler-${reference}`, `sched-flow-vector-${reference}` | Keep: native CPU replay, producer clock regression, producer/SMT probes and distinct lifecycle, scheduler, contention and vector comparisons. The reference targets are conditional on explicitly selected installed dependencies. `sched-flow-smt-replay` is enabled only for the bound development fixture. |
| `benchmarks/io-workloads/CMakeLists.txt` | `sched-flow-io-workloads`, `sched-flow-storage-reference` | Keep: FILE/TCP replay and installed liburing storage comparison. |
| `benchmarks/memory/CMakeLists.txt` | `sched-flow-memory`, `sched-flow-memory-scheduler`, `sched-flow-memory-capacity`, `sched-flow-memory-remote-free`, `sched-flow-memory-pressure`, `sched-flow-memory-credit-diagnostic`, `sched-flow-allocator-${name}` | Keep: baseline, installed scheduler, capacity/remote-free/pressure/credit diagnostics and optional allocator comparisons. Scheduler, Linux-only and external allocator variants depend on explicit CMake options. |
| `benchmarks/perf-obs-02/CMakeLists.txt` | `perf-obs-02`, `perf-obs-02-notify-test`, `perf-obs-02-actual-work-test`, `perf-obs-02-verification-test`, `perf-obs-02-placement-test`, `perf-obs-02-overlap-test`, `perf-obs-02-validity-test`, `perf-obs-02-measurement-test`, `perf-obs-02-retry-test`, `perf-obs-02-zero-test`, `perf-obs-02-overflow-test`, `perf-obs-02-streaming-test`, `perf-obs-02-observer-test`, `perf-obs-02-wakeup-counter-test` | Keep: matched direct/TS/VES workload plus correctness/diagnostic regression executables. The last three counter-specific targets are conditional on `PERF_OBS_02_RUNTIME_COUNTERS`. `matched-routes` and counter integration tests invoke Python fixture runners rather than additional executables. |
| `benchmarks/pressure-workloads/CMakeLists.txt` | `sched-flow-pressure` | Keep: cancellation, memory-pressure and shutdown workloads. |
| `benchmarks/scan/CMakeLists.txt` | `sched-flow-scan` | Keep: installed sequential-scan fixture. |

Python entry points and tests remain in the directories named above; shared
validation/scoring is `benchmarks/evaluate.py`. The root `benchmarks/` Python
tests exercise cross-family helpers and release checks. No Python benchmark
is invoked by `.github/workflows/format.yml`; CI currently has no benchmark
invocation. The benchmark test suite is a documented developer command, not a
release qualification command.

The unchanged release preflight directly loads
`benchmarks/cpu-workloads/cpu_workloads.py`,
`benchmarks/sample-workloads/native_blocks.py`,
`benchmarks/cpu-workloads/smt_trials.py`, and
`benchmarks/paired-score/whole_arm_descriptor.py`; it also imports
`benchmarks/evaluate.py` and `benchmarks/release_artifacts.py`. Its manifest is
`benchmarks/release-manifest.json`, and the CLI entry point is
`benchmarks/release_preflight.py`. Regression coverage lives in
`benchmarks/test_release_preflight.py` and
`benchmarks/test_release_artifacts.py`. Preserve all of these paths and their
fail-closed behavior. The remaining files under benchmark-family directories
are classified KEEP unless listed above as MERGE, ARCHIVE or REMOVE: native
fixture sources and headers implement the named workloads; Python `test_*`
files protect their adapters, ledgers, scorers and invariants; Markdown files
document their invocation and interpretation. Archived reports are excluded
from active inventory and footprint counts.

The documented runnable command sets are the commands in this README and the
family documents listed above, plus `benchmarks/memory/PAIRED.md`,
`benchmarks/memory/allocator-reference.md`,
`benchmarks/memory/pressure.md`,
`benchmarks/memory/remote-free.md`,
`benchmarks/cohort-handoff/README.md`,
`benchmarks/io-workloads/storage-reference.md`,
`benchmarks/paired-score/README.md`,
`benchmarks/cpu-workloads/SATURATED-SMT.md`,
`benchmarks/cpu-workloads/lifecycle.md`,
`benchmarks/cpu-workloads/memory-hierarchy.md`,
`benchmarks/cpu-workloads/queue-contention.md`,
`benchmarks/cpu-workloads/scheduler-latency.md`,
`benchmarks/cpu-workloads/scheduler-reference.md`,
`benchmarks/cpu-workloads/vector-reference.md`,
`benchmarks/sample-workloads/integrated.md`,
`benchmarks/paired-score/whole-arms.md`,
`benchmarks/release_successor/authority.md`,
`benchmarks/release_successor/claims.md`, and
`benchmarks/release_successor/extensions.md`. Additional runnable performance
commands are documented in `docs/performance/architecture.md`,
`docs/performance/compiler-experiments.md`,
`docs/performance/experiment-protocol.md`,
`docs/performance/hardware-capabilities.md`, and
`docs/performance/profiling.md`. Related audit and release-procedure documents
are `docs/performance/benchmark-inventory.md` and
`benchmarks/release-successor.md`. Those commands remain separate where they
exercise distinct fixtures or release compatibility; this task did not replace
them with wrappers that conceal their arguments or workload semantics.

## Native sequential scan smoke

This development fixture uses the installed managed runtime and its registered
`affine_f32` AVX2 split-mode temporal kernel. It starts one CPU worker, one
I/O owner and one retirement agent; the scan submits no I/O. Run on a Linux
x86-64 AVX2 host with the required io_uring capabilities, CMake 4.4 or newer,
the exact installed liburing, and Python 3.10 or newer. These are engineering
smoke runs for §§33 and 35.6, not release timings or comparison inputs.

From the repository root, choose an allowed CPU for `cpu`. Use a fresh build
directory and a new temporary directory for the installed consumer:

```sh
cpu=0
out=$(mktemp -d)
cmake --preset gcc -B "$out/product" -DBUILD_TESTING=OFF \
  -DSCHED_FLOW_BUILD_URING=ON \
  -DSCHED_FLOW_LIBURING_VERSION="$(pkg-config --modversion liburing)"
cmake --build "$out/product" --parallel 4
cmake --install "$out/product" --prefix "$out/staging"
mv "$out/staging" "$out/prefix"
cmake -S benchmarks/scan -B "$out/consumer" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$out/prefix"
cmake --build "$out/consumer"
scan="$out/consumer/sched-flow-scan"
python3 -B benchmarks/scan.py generate > "$out/scan.trace.json"
python3 -B benchmarks/scan.py generate | cmp "$out/scan.trace.json" -
python3 -B benchmarks/scan.py replay "$out/scan.trace.json" "$scan" --cpu "$cpu" \
  > "$out/scan.run.json"
python3 -B benchmarks/evaluate.py "$out/scan.trace.json" "$out/scan.run.json" \
  > "$out/scan.summary.json"
jq -e '.lost_records == 0 and .work.verified_scans > 0
  and .work.verified_scans == .runtime_counts.delivered
  and .work.bytes_read_per_scan == 16384 and .work.bytes_written_per_scan == 16384
  and .overall.offered == (.overall.submitted + .overall.never_submitted)' \
  "$out/scan.summary.json"
```

The standalone `benchmarks/scan` CMake project has no install rules. Its
producer sleeps to absolute offsets in a separately generated ledger, makes
one admission attempt per reached offer and stops submitting at the cutoff.
The default workload reads and writes 4,096 contiguous floats per scan
(16 KiB in each direction). The seed determines both the input values and the
window positions. Each offer has its own output slice. After draining, the
runner verifies every element of accepted scans against the same `2*x+1`
arithmetic and checks that all other slices are unwritten. Reuse the same
ledger bytes to replay equivalent work.

The run JSON has one authoritative `status` row per scheduled ID, even for
unsubmitted offers. It records producer submission and decision return,
the runtime's acceptance or rejection, actual kernel start and end, runtime
delivery, and callback entry (`finish_ns`) wherever each applies. The final
runtime counters must agree with the admission and receiver records. The
scorer uses callback entry for completion, runtime start/end for service,
and acceptance/start for queue delay. Deadlines are scoring targets for
this CPU fixture; they do not cancel queued or running scans.

The observation cutoff remains fixed during drain. Late deliveries do not
become in-window completions. Unfinished age is measured from the intended
offer time; `unfinished_age_ns.max` is null for an empty observed cohort.
`accepted_after_cutoff` counts decisions known to have accepted after the
cutoff, and `cutoff_admission_unknown` counts cases where lost telemetry
prevents that distinction. Missing runtime timestamps have separate loss
counts and do not imply missing authoritative dispositions. A loss-free
run can still fail the existing producer-lag gate. CPU and fault totals
include drain and exclude setup and result verification; peak RSS includes
setup, and payload bytes are allocated capacity rather than measured traffic.

Exercise trace loss and scorer rejection of malformed evidence:

```sh
python3 -B -m unittest discover -s benchmarks
python3 -B benchmarks/scan.py generate --count 128 --spacing-ns 0 \
  > "$out/loss.trace.json"
python3 -B benchmarks/scan.py replay "$out/loss.trace.json" "$scan" --cpu "$cpu" \
  --defer-trace-drain > "$out/loss.run.json"
python3 -B benchmarks/evaluate.py "$out/loss.trace.json" "$out/loss.run.json" \
  > "$out/loss.summary.json"
jq -e '.lost_records > 0 and .missing_trace_timestamps > 0
  and (.capture_gate_pass | not) and .runtime_counts.rejected > 0
  and .overall.offered == (.runtime_counts.offered + .overall.never_submitted)' \
  "$out/loss.summary.json"
jq '.events += [.events[0]]' "$out/scan.run.json" > "$out/bad.run.json"
! python3 -B benchmarks/evaluate.py "$out/scan.trace.json" "$out/bad.run.json"
```

## Measurement and decisions

For each offered cohort and work class, report offered and submitted rates,
rejects, expirations, never-submitted offers, completion and on-time
throughput, accepted deadline misses among due accepted offers, and all-offer
deadline failures among due offers (includes any rejected, unsubmitted, or
unfinished due offer). Also report the count and age distribution of
accepted unfinished work and separately of unsubmitted offers. Deadlines
after cutoff are right-censored for the due-cohort calculation. Conditional
latency distributions for completions and rejection responses are accompanied
by their denominators. Measure producer lag, accepted-to-start queue time,
service time, and offered-to-completion latency separately. This calibration
collapses acceptance/readiness/eligibility and execution end/delivery; it
has no dependency, token, native operation, or retirement events.

For integrated evaluation, use paired fresh-process fixed/candidate replays
with identical inputs and resources, alternating order across at least
five independent pairs per case and load. Fix the fixture sizes, seed lists
and absolute arrival schedules before tuning. Score each class separately,
including the smallest legal background work unit. Freeze a candidate
before opening the held-out seeds. Any subsequent retuning requires new
held-out inputs. Record all pairs and invalid runs with reasons; predeclare
the number of replacement pairs allowed. For real tests, collect an
independently timestamped offer ledger and authoritative runtime accounting;
record trace loss separately and mark affected measurements inconclusive.
As a starting data-quality gate, reject timing comparisons when trace loss
is nonzero, any offer is unsubmitted, or producer-lag p99 exceeds 250 µs.
Still publish such outcomes, including the missing work.

Use these provisional, pre-tuning **comparison** thresholds for each
supported case and class. These are engineering budgets, not universal
release promises. Quantify uncertainty using paired run-level comparisons
(or a documented paired block bootstrap for longer runs). Label any metric
whose interval overlaps its decision boundary inconclusive; do not claim a
pass or select a winner from a noisy point estimate.

| Comparison | Threshold versus fixed baseline |
|---|---|
| Correctness and progress | No lost or duplicate terminal disposition, capacity violation, stranded obligations, or starvation; all accepted work retires on a successful drain within the predeclared fixture budget. |
| Rejection and all-offer deadline failure | Neither fraction increases by more than 0.5 percentage points; also publish accepted-only misses and expiry, by class. |
| Unfinished work | Count per offered job increases by at most 0.5 percentage points; oldest accepted age grows by at most 1 ms. Use zero oldest age only for an empty outstanding cohort. |
| Progress and throughput | On-time goodput and completion throughput each at least 98% of baseline. |
| Cost | CPU seconds per on-time completion at most 105% of baseline; peak retained bytes and incremental peak RSS each at most 105%. Declared hard capacity limits still apply. |
| Latency | Completed p99 at most 105% of baseline per class; a latency-motivated change must improve at least one predeclared target class's p99 by 10% or more while meeting every other guardrail. |

Undefined or zero ratio baselines require an applicable absolute budget
predeclared in the lab manifest; otherwise mark the comparison inconclusive.
For a cost-motivated experiment, predeclare a ≥10% improvement in CPU per
on-time completion or peak retained memory; keep the latency and progress
guardrails. Faster conditional latency can follow from shedding harder
work. CPU savings from starvation and throughput gains from moving queues
or retaining more memory are also visible through the companion metrics.
Begin in observation/fixed mode. For later adaptation, vary one legal
parameter family at a time; preregister its minimum, hysteresis, dwell,
rollback and action order. Recheck service time, pressure, misses and
progress before accepting an action based on queue delay.

Report sample counts with every percentile. The evaluator describes low
percentiles on short runs, and suppresses p99 when fewer than 100 expected
samples lie beyond that percentile. The same floor requires at least one
million completed observations for p99.99 and ten million for p99.999
*per claimed population*. It is a support heuristic, not a confidence
interval. Quantify dispersion across independent repeats or appropriate
time blocks and inspect phase changes and correlation before extreme-tail
claims. For zero failures, `3/N` is an approximate one-sided 95% bound
only under an independent-trials model; it is not used as a guarantee for
these correlated offers.

## Integrated release matrix (pending)

Use a simpler fixed policy as reference: fixed legal admission and retained
capacity caps, FIFO among equally eligible work, fixed producer and I/O
depths, one-completion waits, no background pressure feedback, and unchanged
correctness, minimum work, and starvation protections. Predeclare concrete
cap values, affinity, workers, physical core/SMT pair layout, owners and
management threads, active permits, block/tile sizes and pressure envelopes
for each fixture. Keep control capacity, deadlines, cancellation, retirement
and safety rules identical across paired comparisons.

| Case | Release fixture and what to record |
|---|---|
| Sequential scans and dependent random access | Replay the two kernels individually and mixed on cache-resident and larger-than-LLC buffers. Pin working-set size, seed, bytes/tile, stride and traversal. Record cold and warmed observations separately. |
| Mixed TS/VES and saturated SMT pairs | Replay the same class mix with parked siblings, compatible TS sibling work and the explicit throughput profile. Count threads separately from permits, detect migration, record portable/ISA path and memory bandwidth estimates. |
| Read/write pipelines | Use a pre-sized, authorized scratch file; record bytes, offsets, queue depth, cache/direct mode and durability. Keep buffer-return, CQ and callback delays separate. |
| Persistent receives | Use an authorized isolated fixture and fixed packet sizes/arrival trace; declare producer/link capacity, record buffer and delivery ownership and final-event retirement. |
| Cancellation storms | Inject a seeded schedule of stop requests at idle, queued and active stages; keep offered operations running independently, record effects and cancel-to-retire, count still-owned resources. |
| Memory pressure | Use a bounded lab memory limit with a predeclared demand ramp; record charge, mapped/resident memory, faults, reclaim/compaction, cache events, and traffic estimates separately. |
| Shutdown under load | At a trace offset begin shutdown while offers continue; classify pre/post-close offers, obligations still outstanding and shutdown-to-quiescence. Report timeout as incomplete and preserve owners. |

Vary one workload dimension at a time: use nominal, near-knee and
overload phases, preserving both intended and actual arrival times. Use
separate calibration and held-out traces for each fixture. Record kernel,
toolchain, affinity, CPU/NUMA/SMT layout, frequency/thermal policy, memory
limits, runtime policy and enabled capabilities. Break out queue,
dependency, token, device service, memory release, callback retirement and
receiver delivery using §33 timestamps where observable. Record PMU
events with time enabled/running and scaling when available; mark privilege
or counter limits rather than inferring per-task DRAM use.

The release matrix requires an integrated runtime, its trace/accounting
adapter and valid fixtures. The local calibration does not exercise TS/VES,
SMT pair policies, native I/O, network, cancellation, deliberate memory
pressure, or runtime shutdown. The A3 named Linux tuple provides local
correctness evidence; the device/network fixture and authorization
requirements in the lab inventory still apply. Performance results would
complement the correctness evidence required by §35.6.
