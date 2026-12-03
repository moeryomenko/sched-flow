# Performance evidence

Inputs: [lab inventory](../docs/platforms/lab-inventory.md) and
`specs/sched_flow.spec.md` §§33 and 35.6 (SHA-256
`54ce8208cb7962ccc5edaa41596fb5bd7d3df36cf0053091bd9ec9449ba56669`).

## Local calibration

Run on the authorized Arch Linux x86-64 host with CPython 3.10+ and the
standard library. From the repository root, no project build is needed:

```sh
out=$(mktemp -d)
for split in calibration evaluation; do
  for repeat in 0 1 2; do
    python3 -B benchmarks/load.py "$split" "$repeat" > "$out/$split-$repeat.trace.json"
    timeout 15s python3 -B benchmarks/calibrate.py "$out/$split-$repeat.trace.json" \
      > "$out/$split-$repeat.run.json"
    python3 -B benchmarks/evaluate.py "$out/$split-$repeat.trace.json" \
      "$out/$split-$repeat.run.json" > "$out/$split-$repeat.summary.json"
  done
done
```

Use fresh processes and keep all runs and trace hashes. A replay uses an
absolute monotonic offer schedule independent of completions. A late producer
does not shift arrivals: the runner records actual submission time and the
evaluator counts every scheduled offer, including offers never submitted
before the cutoff. The evaluator is a separate process and checks that every
run matches the exact input bytes. Summary quantiles use nearest rank.

The reference has one worker, FIFO for all jobs, 32 waiting slots plus one
running slot, immediate rejection when full, and expiration at dispatch
when the deadline has passed. Running work finishes without preemption.
The observation cutoff is fixed; work still queued at cutoff is not drained,
and results from the last running job after cutoff are censored. Before the
clock starts, build an 8 MiB sequential byte array and a 1 MiB randomized
single-cycle index array (seed from the trace) and warm each kernel 32 times.
Jobs use a byte sum across a 16 KiB sequential window or 8,192 dependent
index loads. These are interpreter-level workload proxies on one worker.
The producer thread and worker contend for the GIL on ordinary CPython;
their lateness and CPU totals include harness overhead. Process peak RSS
also includes setup, trace and observation storage. The payload-byte field
is explicit array capacity; it excludes scheduler objects and allocator
overhead. CPU time and fault deltas cover producer start through worker and
producer exit, including a possible final in-flight job beyond the cutoff;
they exclude setup and serialization.

Inputs and rules below are fixed before executing the recorded calibration:

| Split | Repeats | Seeds | Offer pattern, each 0.5 s phase |
|---|---:|---|---|
| Calibration | 3 | 101, 102, 103 | 250/s, 4,000/s, 4,000/s |
| Independent evaluation | 3 | 701, 702, 703 | 500/s, 6,000/s, 6,000/s |

Each phase uses evenly spaced offers; the seeded workload mix selects one
scan per four offers in expectation, with independent window positions or
chase starting indices. Relative deadlines are 3 ms for scans and 8 ms for
chases. Load points are exploratory engineering inputs, not service targets.
The evaluation inputs are reserved for an independent replay of the fixed
rules; no input, policy, or threshold is selected from their results.
Only one reference policy runs in this calibration.

See the [recorded local calibration](calibration-results.md) for all six
run summaries and capture limitations.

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
