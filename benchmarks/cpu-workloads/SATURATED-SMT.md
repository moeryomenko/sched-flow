# Saturated SMT development protocol

Base: a426991e1b0dce319d805b58f6fee991a2b373ae.
This additive proposal does not change release preflight, existing receipts, or product code. The statistics tool consumes future integrated runner receipts; it is not itself a runtime benchmark or a receipt authenticator.

## Runner contract (implementation pending)
Use the existing smt.cpp runtime ownership and publication path as the integration point. Add a separate source-tree-only target. Preallocate bounded slots, use generation IDs, and recycle a slot only after terminal callback and runtime reference retirement are established. A busy publication is not accepted. Never block a worker waiting for another task. Coordinator refills to 8–32 ready tasks per active worker; measure queue starvation per core and class. Use 10 s warmup, 30–120 s measurement, then bounded drain. Count useful units completed in the measurement interval; separately record carry-in/out and all accepted outcomes. Verify every output and reject duplicate IDs. Record actual permit occupancy, overlap, CPU residency and queue depths; no inference from configured limits alone.

Use scalar integer/branch, AVX2 and AVX-512 FMA with equal scalar operation counts, dependent pointer chase and vector streaming. ISA dispatch must check CPUID and OS extended-state support. Compile ISA kernels separately, verify disassembly and prevent dead-code elimination. TS/VES mix 100/0, 75/25, 50/50, 25/75, 0/100 by calibrated useful work; report per-class rates. Use 16 KiB and 512 KiB per core, 32/96/192/512 MiB and 2 GiB aggregate. Keep buffers private for writes, cache-line aligned, and aggregate footprint equal across arms. First-touch before warmup. Add phase changes every 5 s. Use sysfs sibling pairs and actual affinity; test 1,2,4,7 cores with coordinator on separate core; 8-core run is a separate shared-coordinator experiment.

Fixed1 and fixed2 must enforce actual per-core limits. Adaptive must use the real runtime controller, not a fixed2 alias. If absent, report unsupported until implemented. Proposed controller: 100 ms windows, 3-window hysteresis, 500 ms minimum dwell, explore second permit under backlog, retain only if useful throughput improves by 5% and class p99 remains within 10%; revert at task boundaries, never revoke running permits. Separate calibration from held-out runs. Report transitions and occupancy.

## Statistics
Randomize three-arm order within each independent block; use fresh processes, same workload seed and config, thermal stabilization, at least 20 blocks per scenario. Pilot separately. Use paired log throughput ratios and bootstrap whole blocks, not individual tasks. The supplied script computes exploratory pointwise 95% intervals only. For confirmatory comparisons preregister primary scenarios and apply Holm correction or simultaneous intervals. Report per-class p50/p95/p99/p99.9, starvation, rejected and unfinished work, cycles/instructions, cache misses, context switches, migrations, frequency and temperature. PMU unsupported is not zero; modeled bytes are not measured DRAM traffic. Use a separate open-loop latency test to avoid coordinated omission. Record boot ID, binary digest, topology, kernel, compiler, BIOS, memory speed and background load.

## Proposed acceptance (not release criteria)
Zero incorrect/duplicate/lost outcomes; all accepted work retires; no permit violations; queue nonempty >=99% of measurement per active core/class; no trace loss; no unexpected CPU placement. Adaptive must exercise both permit states in phase-switch. Compare against both fixed arms; require lower confidence bound >=0.97 against each on primary scenarios, and >=1.05 against fixed1 in preregistered SMT-beneficial cases. Per-class p99 upper ratio <=1.10 versus selected fixed reference, with open-loop matched offered rate; no starvation. Fail or mark inconclusive when intervals cross thresholds. No automatic release promotion. Keep existing manifest, preflight and release cohorts unchanged. Run existing release checks unchanged after applying any future integration.

## Receipt input for exploratory analyzer
JSONL, one object per arm: scenario, block, policy (fixed1/fixed2/adaptive), config_digest (same within block, excluding policy), status (valid), queue_nonempty_fraction (minimum across required queues), trace_loss, errors, seconds, completed_units. Runner must independently audit all invariants before setting valid. Mixed units must use a preregistered normalization; retain raw per-class counts. Analyzer does not validate latency, placement, provenance or release readiness.

Run: python3 benchmarks/cpu-workloads/saturated_stats.py trials.jsonl

## Integrated development runner

The implementation uses the source-private integrated runtime fixture from
`smt.cpp` on each selected physical core. The two CPU agents on each core
charge the same core ledger. Both fixed policies use the same sibling
topology. Each owner also starts its native I/O and retirement agents.
The runner assigns these auxiliary agents to the coordinator core and verifies their affinity at startup. It pins the
coordinator after runtime startup. The eight-core case shares a physical
core with the coordinator.

The opt-in target uses caller-owned runtime slot storage. Existing runtime
callers retain the embedded slot array. Each accepted task has a per-core
generation ID. The fabric removes its work record before invoking the
terminal callback. The callback publishes its final writes before the
coordinator verifies and reuses the slot. There are 32 pending offers per
core, including running work. The auditor derives a conservative ready
interval from publication return to fabric dispatch, then takes the union per
core and class. It reports measured starvation even when a queue had capacity.
The runner also samples the actual core ledger and the trace records measured
work-body overlap across CPUs. The trace has a fixed one-million-task cap per
core. Overflow and a drain timeout invalidate the attempt. Use the wrapper's
process timeout to bound failures during initialization and join as well.

Configure and build from the candidate source tree:

```sh
cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON \
  -DSCHED_FLOW_LIBURING_VERSION=2.15 -DSCHED_FLOW_BUILD_SATURATED_SMT=ON
cmake --build --preset gcc --target sched-flow-saturated-smt --parallel 3
bin=build/gcc/tests/runtime/sched-flow-saturated-smt
timeout 20s "$bin" 1 fixed1 50 0 1 200000 scalar-integer 0 42 > fixed1-smoke.jsonl
timeout 20s "$bin" 1 fixed2 50 0 1 200000 scalar-integer 0 42 > fixed2-smoke.jsonl
```

Arguments select physical cores, policy, VES task percentage, warm-up
seconds, measurement seconds, steps per task, workload, footprint in KiB
and seed. Two optional arguments select the scheduled offer rate per core
and the background traffic budget in MiB/s. Zero selects the default
closed-loop mode or disables background traffic. The workload, footprint
and seed default to scalar integer,
zero, and 42. A 10-second warm-up with 30 to 120 seconds of measurement
uses saturation mode. Other timings are smoke mode. The `adaptive` arm starts with one permit and changes the actual fabric core
limit under its dispatch lock. Use `adaptive` in the same position as
`fixed1` or `fixed2`.

```sh
timeout 30s "$bin" 1 adaptive 50 0 7 20000 phase-switch 512 52 > adaptive-phase.jsonl
```

The controller observes nominal 100 ms windows and waits at least 500 ms
between permit changes. An eligible window has confirmed backlog, positive
retired work, no sample overflow, and an observation within 110 ms. The
first 100 ms after an applied change is excluded. Both permit states use
three contiguous eligible windows in the same workload phase and state.
The controller computes nearest-rank p99 from the combined retirement
latencies, with at least 100 raw samples per active class. Each cohort
counts retirements from the first 100 ms of each window, for 300 ms of
sampled exposure. Retirements in the gap between the nominal window end
and a late observation still count in the trial, but the controller
excludes both their work and the gap from its rate. Equal sampled
exposure lets the guard compare cohort useful-unit counts directly.
A new baseline is chosen at exploration once dwell permits it.

Three consecutive guard decisions are required. The controller seeks at
least 5% more useful work per second and allows a maximum 10% p99 increase
per class. The rolling cohorts overlap, so their decisions are correlated.
Three adverse decisions trigger fallback after dwell. Three unusable
decisions without a usable cohort also trigger fallback. Clean windows
rebuilding a partial cohort neither add to nor reset the unusable count.
Starvation, late observation,
sample overflow, a permit change or a new phase clears cohort history.
The controller holds fallback for the phase and refreshes the baseline
when the phase changes.

Adaptive captures identify controller observation version 2. Individual
windows and guard cohorts have separate counts, p99 and useful units.
The auditor uses the per-task collection observation index and membership
markers to rederive which retirements contributed to each completed
window, the exact pooled p99 and the guard decisions. Unclosed windows
supply no controller evidence. Historical captures retain their original
single-window audit rules. Earlier held-out results apply to the historical
controller. Calibrate and freeze this controller before a fresh held-out
run. Adaptive mixed workloads return 77 until their work units can be
normalized.

The trace includes sequenced permit commits, settlements and applied
limit changes at the fabric lock. The auditor replays the ledger from
zero through drain, checks minimum dwell and reports permit carry-in,
carry-out, reduction convergence, limit residency and actual body
overlap in each state.

| Workload | Useful unit | Output verification |
|---|---|---|
| `scalar-integer` | One modular recurrence step | Independent affine exponentiation |
| `branch` | One data-dependent branch iteration | Scalar arithmetic reference, precomputed |
| `avx2-fma`, `avx512-fma` | One lane FMA, 64 per step | Independent scalar `std::fma`, finite outputs, absolute tolerance 1e-6 |
| `pointer-chase` | One dependent load | Seeded shuffled cycle, expected endpoint from the permutation |
| `vector-stream` | One streamed 32-bit element | Periodic-prefix checksum |
| `mixed` | Recurrence step for TS, dependent load for VES | Separate reference for each class |
| `phase-switch` | Recurrence step in even phases, dependent load in odd phases | Separate reference for each phase type |

Memory workloads accept 16 and 512 KiB per core, or 32768, 98304,
196608, 524288 and 2097152 KiB aggregate. The allocation is rounded and
distributed by whole cache lines with constant total size across policy
arms. The workload arrays are read-only after initialization, with private
writable result storage per task. The stream footprint must hold the
requested steps per task. For SIMD dispatch, the runtime's pinned CPU
probe checks CPUID, OSXSAVE, and XCR0 for every selected sibling. SIMD
kernels compile in separate translation units.

The class percentage controls offered task counts. Within homogeneous
workloads, each class uses the same operation count per task. Mixed and
phase-switch results retain separate units and require independent
calibration before any combined contrast. Phase assignment uses the
scheduled five-second measurement boundaries and the task submission time.
A carry-out task may complete in the subsequent phase and retains its
submission-phase type.

Capture a fresh process with metadata and preserve every attempt:

```sh
python3 -B benchmarks/cpu-workloads/saturated_capture.py \
  --out /tmp/unique-fixed2-smoke --candidate-patch /absolute/candidate.patch \
  --cmake-cache build/gcc/CMakeCache.txt \
  "$bin" 1 fixed2 50 0 1 200000 scalar-integer 0 42
python3 -B benchmarks/cpu-workloads/saturated_audit.py \
  /tmp/unique-fixed2-smoke/trace.jsonl --trace-sha256 "$trace_pin" \
  --environment /tmp/unique-fixed2-smoke/environment.json \
  --binary-sha256 "$binary_pin" --patch-sha256 "$patch_pin"
python3 -B -m unittest discover -s benchmarks -p 'test_saturated*.py'
```

Obtain the three SHA-256 pins independently of the capture. The audit
checks internal trace consistency and compares the environment receipt
against those pins. Provenance matching does not establish custody or
external authenticity. Add `--perf` to capture raw counters with perf
when access is available. The capture preserves its exit status and raw
counter runtime and multiplexing fields. CPU frequency samples are
reported separately from effective frequency, which remains unavailable.
The capture reports no measured DRAM bandwidth.

## Matched offered-rate and contention runs

For scheduled arrivals, use the same per-core rate, duration, seed,
and 10 ms scheduled-arrival-to-retirement deadline in each arm. The
ordinal determines each scheduled timestamp, class and phase. The
runner samples the attempt clock immediately before calling publication. Every offer
appears exactly once as a retired task or an explicit drop. Drop
dispositions distinguish publication rejection, backlog rejection,
admission timeout, and the admission cutoff. An accepted task that
retires after its deadline keeps its runtime retirement evidence and
counts as a retirement timeout. The runner does not cancel it.

The audit separates dispositions by scheduled warmup or measurement
window and scheduling class. Accepted-task percentiles remain available
for diagnosis. The all-offer p99 ranks rejected or timed-out offers
after all timely results. It reports null and marks the percentile
nonfinite when its rank reaches the failed population. Admission stops
at the cutoff. The drain includes accepted tasks from in-window arrivals
even if retirement falls after the cutoff. The schedule and capture
storage are bounded at one million offers per core.
```sh
timeout 45s "$bin" 1 fixed1 50 10 5 200000 scalar-integer 0 42 100 > fixed1-open.jsonl
timeout 45s "$bin" 1 fixed2 50 10 5 200000 scalar-integer 0 42 100 > fixed2-open.jsonl
timeout 45s "$bin" 1 fixed2 50 10 5 200000 pointer-chase 32768 42 0 512 > background-smoke.jsonl
```

The background thread occupies the coordinator core's sibling and
first-touches a private 64 MiB buffer there. Each 10 ms it writes one
word per selected cache line up to the configured budget. Reported
modeled bytes cover warm-up and measurement and are not DRAM bandwidth.
The eight-core shared-coordinator case does not offer this mode.

## Development evidence limits

The runner and audit retain smoke or unqualified status. Calibration
and a complete three-arm held-out cohort remain necessary
for the proposed confirmatory suite. Adaptive mixed work also requires
calibrated normalization. The analyzer
requires 20 complete matched blocks per scenario and uses 10,000 seeded
whole-block draws. Its exploratory output includes pointwise and
Bonferroni-adjusted bootstrap intervals across the submitted family.
A confirmatory interpretation requires independent evidence for every
trial and a family declared before collecting the held-out runs.

## Prospective deadline endpoints

Freeze a new held-out family, schedules, the 10 ms deadline, the fixed1
reference, and two upper limits before collecting data. Set
`adaptive_absolute_budget_percent` to the largest acceptable adaptive
miss percentage and `adaptive_vs_fixed1_margin_pp` to the largest
acceptable increase over fixed1, in percentage points. Supply both as
finite JSON numbers from 0 to 100 in a deadline configuration object.
Use service requirements to choose these limits.

For each open-loop arm, independently audit the original trace with all
three provenance pins, and verify eligibility, independence, randomized
order, matching configuration and seeds against the preregistration.
Record a comparison JSONL object with exactly these fields:

- `scenario` and `block` identify the scenario and independent block.
- `config_digest` identifies the same configuration in all three arms of
  a block, including schedule, topology, workload and matched seed.
- `schedule` contains the preregistered `offered_per_core_per_second`,
  `warmup_seconds` and `ves_percent` integer settings.
- `audit` is the complete JSON object emitted by `saturated_audit.py`
  for that arm with `provenance_pins_matched: true`.

Use distinct scenario names for saturation rows and open-loop rows.
Include the legacy saturation rows in the same file when they belong
to the preregistered family. Supply all three policy arms for every
block and at least 20 complete independent blocks per scenario.

```sh
python3 -B benchmarks/cpu-workloads/saturated_stats.py comparison.jsonl \
  --deadline-config prospective-deadlines.json
python3 -B -m unittest discover -s benchmarks -p 'test_saturated*.py'
```

The analyzer checks the implied schedule and per-class populations,
disposition conservation, topology, and p99 rank finiteness. The
independent auditor verifies the exact p99 duration from task records.
The analysis assumes the wrapped outputs are genuine and the cohort
matches the preregistration. Keep raw traces, invalid attempts and
their reasons alongside the comparison input.

For each class, each block supplies adaptive's percentage of scheduled
measurement offers that missed their deadline and its difference from
fixed1. All dispositions other than on-time retirement count as misses.
Deadline percentages aggregate across measured cores within a block.
The estimates average equally across independent blocks. All-offer
p99 contrasts are per core and class, because core percentiles cannot
be combined into a pooled percentile. Their block ratios use a
geometric mean. A nonfinite reference makes the contrast inconclusive.
A nonfinite candidate with finite reference contributes positive
infinity (serialized as the string `"infinity"`), including when
resampled. All four paired finiteness counts are retained.

The same block resamples drive all estimable endpoints in each scenario.
The Bonferroni family includes throughput rows submitted with the run,
deadline endpoints, and p99 contrasts, including any nonestimable
contrasts. An adjusted upper bound at or below its configured limit
passes, and an adjusted lower bound strictly above it fails.
Other results are inconclusive. The adaptive versus fixed1 all-offer
p99 contrast uses the preregistered 1.10 ratio limit. Treat p99 and
deadline misses as separate endpoints. This opt-in analysis applies to
prospective comparisons. The output remains exploratory,
development-only, and carries a null release score.

The optional final argument `successor-v1`, after the background rate, selects
a versioned development open-loop block with a 4 ms offer deadline. It
requires a nonzero offered rate. Unversioned invocations retain the 10 ms
deadline. The auditor checks the version and deadline together and derives
outcomes from the recorded schedule and retirement timestamps. This block
remains development-only; it does not establish whole-arm geometry, custody,
or qualification population floors. The existing per-core trace limit
remains one million offers.
