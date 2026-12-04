# Bounded native benchmark samples

`sample_design.py --llc-bytes BYTES` prints the planned per-case, per-load block counts,
per-class observation allowances and hard budgets. The load names are input
geometries. Calibration must establish whether the names describe the actual
operating points. The allowance is a hypothesis about observations that could
be collected, not an admission estimate, a measured count, or permission to
run the fixture.

The target LLC is an explicit planning input, independent of the host running
the planner. Without it, cache cells are `target-required`; cells outside an
adapter's hard bounds are `unsupported`. The plan records the required element
count and input extent for each feasible cache cell. The scan adapter allows a
128 MiB source plus up to 64 MiB of independently verified output, so a
96 MiB target has feasible above-LLC scan cells. At 128 MiB or above those scan
cells are unavailable. The size classes describe the input-buffer geometry;
the number of unique bytes actually accessed in a block can be smaller.

## What one pair measures

An arm is a fixed sequence of fresh native processes. A block starts with a
new runtime, fixed absolute offer schedule, common observation cutoff and
bounded drain/teardown. Use the same block ledgers and hard resources in both
arms. Run one entire arm then the other; reverse the order for the next pair.
Seed coordinates fix the block sequence before execution. Within a CPU pair
the graph is fixed, positions vary by block, and mixed input groups shuffle
their class order while preserving the number of offers per class. Change
the seed/graph between independent pairs. Run at least five independent pairs
per geometry; block resets are **inside** a repeat and do not supply extra
independent repeats. Calibration and fresh held-out master seeds and artifact
custody belong to the release protocol.

The measured population is a mixture of observations in repeated bounded
episodes under that geometry. This is appropriate for restart-defined
lifecycle fixtures (memory ramps, cancellation frames, persistent stream
episodes, shutdown); it cannot establish continuous saturated steady-state
behavior or exclude long-lived starvation outside the episode horizon.
Cache preparation is an episode property: `cold` flushes the input once,
`warm` primes it once. Later offers can reuse cache lines in either arm;
there is no per-offer cold/residency assertion. Fitting CPU mixed input
sizes fit jointly; above-LLC mixed inputs each exceed the observed LLC.
The installed fixture must be able to fit the selected geometry within its
real caps. Shuffling classes avoids locking the admission pattern to a single
class order, but does not prove independence.

The design budgets for at least 12,500 observations per eligible population
per arm, allowing margin above the 10,000-completion p99 floor. Cancellation
targets use stop-to-payload-return observations by stop phase; shutdown
quiescence contributes one observation per successful lifecycle. Count-only
or unavailable populations remain explicit. For example, at most one held
pre-seal job completes per shutdown block, and post-seal jobs have no
completion population. Apply the floor to **actual** observations; do not
pool classes, arms, different geometries or independent repeats.

`audit` streams one bounded receipt per side, rejects duplicate JSON members,
and checks matching ledgers, ordinal continuity, one native binary and
controls per arm, and actual monotonic arm order. Use one host and boot for
both arm clocks. It derives effective settings, capacity, and resource
availability from native evidence. It requires exactly one effective mode
change for a contrast; A/A remains a diagnostic. It recomputes normalized
outcomes from native rows and reports the denominators at cutoff, including
unsubmitted work, accepted unfinished work, pending admission, rejection,
expiration, effects, and late drain. Use the same declared deadline inputs;
only FILE enforces these deadlines through native expiry. The histogram
returns an inclusive nearest-rank p99 bucket, exact for small values and
with relative bucket width at most 1/1024 thereafter. It is not a confidence
interval. Keep invalid blocks and their reasons. Loss, unavailable required
observations, fallback, partial shutdown, missed offers and lag failures
yield an inconclusive pair, never a shorter supposedly valid pair. Audit
counts authoritative terminal outcomes at cutoff as evidence of acceptance,
but leaves lost admission timestamps missing. A successful admission return
or an observed execution start before cutoff can also prove acceptance.
With no such upper bound at cutoff, admission stays unknown. Audit reports
sequential quarter counts to expose gross drift; compare the block
sequence and class metrics for phase changes and dependence before accepting
the design. Inference uses paired run-level estimates; it does not treat the
individual observations as independent or replace a missing pair.

A current scan receipt records the native drain setting and the requested
setting separately. Per-attempt draining cannot overflow; deferred draining
must preserve exactly each trace ring's prefix. Startup cache preparation
and LLC metadata are recorded outside the rings and remain required even
when trace timestamps were lost. Audit recomputes the warm prime sum from
the seeded binary32 input at the reported stride, including the native final
element read, without allocating or walking the working set. Historical
receipts without drain evidence
can establish only that the retained prefix and counters are compatible with
a drain scheme. If an older sample receipt also lacks both cache and LLC
observations, audit keeps the authoritative dispositions and reports
`legacy-scan-cache-unavailable`; that receipt does not support a cache claim.

## Adapter coverage and resource scopes

| Fixture | Native support and limits |
|---|---|
| Scan, chase, mixed affine/chase | Registered temporal AVX2 split-mode kernels and explicit startup preparation. `background` is one checked dependent load in one registered probe segment (one chain, one hop, no prefetch). It has a distinct population; the public product routes it through normal CPU class 0, so no claim is made about a dedicated background service policy. |
| Mixed TS/VES, SMT | TS and VES are distinct classes in the existing adapter. Integrated SMT pairing/explicit throughput are unsupported. The external sibling control does not substitute. |
| FILE, TCP | Buffered memfd FILE compares notification at the fixture's single-slot intake mailbox, on the same managed buffered FILE backend. Ordinary TCP must report the requested actual backend; fallback invalidates the block. The effect byte field is confirmed sink bytes for FILE and bytes confirmed by local send for TCP. Uncertain FILE effects stay unknown; do not infer them from an error code or missing readback. |
| Cancel, memory, shutdown | Three explicit spacings each. Cancel and memory publish intended arrivals from an independent bounded producer and distinguish publication from serialized admission, exposing backlog even when the previous item, sample, or frame delays admission. Cancellation retains independent stop offsets, actual stop stage and readback/effects. Shutdown's producer continues through the seal and preserves open, overlap, and sealed observations separately. |

Memory pressure is a private 4 MiB mapping and a 3 MiB root charge cap.
Exact mapped extent and charged bytes, sampled `mincore` resident bytes and
incremental sampled process RSS are separate. The nominal/knee/overload
inputs prescribe different arrival rates across the same fill, replacement
and release actions. Reclaim and compaction samples are read-only host
context; PMU observations are sampler-thread measurements with enabled,
running and scaled counts. Missing observations remain null. LLC fills are
an estimate, and per-task DRAM traffic is unsupported. Cancel stop samples
do not establish a true retained peak or a native cancel acknowledgement.
Shutdown records a retained arena through join and proves its later return.
Raw process CPU and faults are process measurements (not per-class work);
CPU and scan use measurement-window deltas, pressure and I/O report
process-lifetime values. Incremental RSS outside the memory sampler and
unexposed TCP per-CQE/retirement clocks remain unavailable. These adapters
do not establish quiet-core or cgroup isolation, storage durability, or
hardware NET.

### Policy evidence consumed by the block audit

| Fixture | `--mode` baseline → candidate | Effective field and native witness |
|---|---|---|
| Scan | `fixed` → `observe` | `effective.admission`: installed fixed CPU admission vs observe, corroborated by the startup root token credits. Both use the same temporal split AVX2 kernel and runtime-owned roles. |
| FILE | `fixed` → `wait-for-offer` | `effective.mailbox`: `yield-poll` vs `wait-for-offer`, with counted yields or semaphore acquires. `effective.backend` stays `managed-buffered-file-avx2`. `repeat` remains an alias for the A/A control. |
| Cancel | `cancel` → `retirement-first` | `effective.retirement_order`: `io-first` vs `retirement-first`, counted on caller-driven turns after queued or committed stop. Commit, stop scheduling, the CPU drive position, and the final drain path stay the same. |
| Memory | `memory` → `keep-pages` | `effective.page_release`: `discard-on-return` vs `keep-pages`, with successful discard counts reconciled against actual lease returns. Both return each logical charge immediately; the latter leaves private pages in the fixture mapping until unmap. |
| Shutdown | `shutdown` → `poll-quiescence` | `effective.quiescence_wait`: `park-quiescence` vs `poll-quiescence`, with wait calls counted after releasing the held callback. Both seal and drain once, with the same hold and recovery deadline. |

These receipts have `control.policy_evidence_version: 1`. The audit checks
`raw.policy` against the requested mode and derives `effective` and
`resources.resource_limits`; the latter separates fixed capacities and role
placement from sampled use. A pair must match these limits, the native binary
hash, workload ledger and unrelated controls. The audit reports those limits
per arm, including the scan LLC descriptor (even without `--llc-bytes`) and
the shutdown arena's one-page obligation through join. The audit can derive
these limits from earlier receipts that carry the underlying raw evidence.
Historical receipts without policy observations retain their outcomes but
cannot supply policy evidence. An unexercised policy remains auditable as
`policy-not-exercised`; native failures and unavailable capabilities remain
separate `invalid-block` and `unsupported` outcomes.

## Reproduce a development block

Build the standalone installed-product adapters from `benchmarks/scan`,
`benchmarks/cpu-workloads`, `benchmarks/io-workloads` or
`benchmarks/pressure-workloads` using the relevant existing README.
The native development command has a three-block maximum and caps CPU
working sets at one million elements. Choose allowed CPU numbers and a
separate physical producer core for the CPU adapter.

```sh
samples=benchmarks/sample-workloads/native_blocks.py
python3 -B benchmarks/sample-workloads/sample_design.py --llc-bytes "$llc_bytes"
python3 -B "$samples" ledgers affine-chase nominal --master 43 --pair 0 \
  --start 0 --blocks 2 --cache warm --working-set fits-llc \
  --llc-bytes "$llc_bytes" --elements 4096 --deadline-ns 4000000
python3 -B "$samples" development affine-chase nominal "$cpu_binary" \
  --master 43 --pair 0 --arm fixed --blocks 1 --mode observe --prefetch demand \
  --cpu "$cpu" --producer-cpu "$producer" --cache warm --working-set fits-llc \
  --elements 4096 --deadline-ns 4000000 --count 6 --cutoff-ns 10000000 \
  > fixed.ndjson
```

For a development pair, replay the same arguments with `--arm candidate`
and an explicit effective change (for example `--mode fixed`), then run:

```sh
python3 -B "$samples" audit affine-chase nominal fixed.ndjson candidate.ndjson \
  --master 43 --pair 0 --blocks 1 --cache warm --working-set fits-llc
python3 -B -m unittest discover -s benchmarks -p test_sample_workloads.py
```

The scaled audit remains inconclusive. To inspect partial runs, use a short
pressure cutoff (retains omissions/late results), `--timeout-control` with
shutdown, `--no-observers` with memory, or `--defer-trace-drain` with scan.
The scan binary's `--validate-input` checks the native ledger grammar and
bounds without allocating the working set or running the workload.
The `ledgers` command only
materializes the deterministic geometry in bounded batches. The release
runner must bind the predeclared ledger hashes, enforce the aggregate arm
wall and storage budgets, and preserve the original block receipts rather
than using the development CLI to run a release comparison.
