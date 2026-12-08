# Native CPU development workloads

This standalone CMake consumer builds against the installed Linux x86-64
`sched_flow::runtime` target. It has no install rules. Its ledgers use a
separate development split and do not produce release comparisons.

## Producer timing diagnostic (partial)

Set `SCHED_FLOW_PRODUCER_DIAG=1` when running the existing replay driver and
redirect stderr to retain the producer timing records. The native process
exports them after its producer and runtime have joined. With the variable
unset, the diagnostic emits nothing and the normal JSON schema is unchanged.
The records include the complete planned-offer sequence, the cutoff row,
clock brackets, process and thread identity, and a validity flag. A `-1`
timestamp means unavailable; zero is a valid timestamp.

Pacing arms are selected only by diagnostic environment variables. Leave them
unset for the baseline. For example:

```sh
SCHED_FLOW_PRODUCER_DIAG=1 SCHED_FLOW_PRODUCER_PACING=clock-nanosleep \
  python3 -B benchmarks/cpu-workloads/cpu_workloads.py replay \
  "$ledger" "$bin" > "$out/run.json" 2> "$out/producer.csv"
SCHED_FLOW_PRODUCER_DIAG=1 SCHED_FLOW_PRODUCER_PACING=hybrid \
SCHED_FLOW_PRODUCER_SPIN_NS=25000 \
  python3 -B benchmarks/cpu-workloads/cpu_workloads.py replay \
  "$ledger" "$bin" > "$out/hybrid.json" 2> "$out/hybrid.csv"
```

Supported arms are `sleep-until`, `clock-nanosleep`, `hybrid`, and
`spin-only`. Hybrid windows are 5000, 10000, 25000, 50000, 100000, or 200000
ns. Absolute sleeps retry `EINTR` against the same monotonic target and fail
explicitly on other timer errors. Hybrid records its spin interval, including
when the deadline is already overdue.

```sh
SCHED_FLOW_PRODUCER_DIAG=1 python3 -B benchmarks/cpu-workloads/cpu_workloads.py \
  replay "$ledger" "$bin" > "$out/run.json" 2> "$out/producer.csv"
python3 -B benchmarks/cpu-workloads/producer_timing.py "$out/producer.csv" \
  > "$out/producer-analysis.json"
```

For scheduler attribution, capture all CPUs with the monotonic perf clock while
the replay runs, then pass the raw trace to the analyzer:

```sh
perf record -a --clockid mono \
  -e sched:sched_wakeup -e sched:sched_switch \
  -e sched:sched_waking -e sched:sched_process_exit \
  -o "$out/perf.data" -- sh -c \
  'SCHED_FLOW_PRODUCER_DIAG=1 python3 -B "$1" replay "$2" "$3" \
    > "$4/run.json" 2> "$4/producer.csv"' sh \
  benchmarks/cpu-workloads/cpu_workloads.py "$ledger" "$bin" "$out"
python3 -B benchmarks/cpu-workloads/producer_timing.py \
  "$out/producer.csv" --trace "$out/perf.data" \
  > "$out/producer-analysis.json"
```

The analyzer rejects malformed records, arithmetic overflow and inconsistent
clock brackets. Its deadline interval is an intersection of observed clock
offset bounds; its API and bookkeeping intervals include timestamp overhead.
Trace attribution requires a complete system-wide trace, no lost records,
matching boot, PID namespace, process start and producer TID, and a unique
blocked-switch, wakeup, and switch-in episode. Runnable preemption is reported
without inventing a wakeup. Missing or ambiguous episodes remain unresolved.
Waking and wakeup timestamps are attributed to the producer TID; their
monotonic values come from perf's trace clock. Do not use this diagnostic as
release evidence or as proof of a performance improvement. The original
scorer and its gates remain authoritative.

`producer_overhead.py` runs randomized, counterbalanced on/off pairs with
independent fixture seeds and saves raw outputs to a new directory. Its
development capture gate is not the research scorer. All attempts, including
invalid pairs, remain in the receipts. An interval from one pair is not
meaningful; sparse samples and measurements from a noisy host are descriptive.

`producer_pacing.py` compares one pacing arm with baseline using randomized
order within fresh process pairs. Use independent pilot seeds to choose a
hybrid window, record that choice, then use a new seed for held-out pairs:

```sh
python3 -B benchmarks/cpu-workloads/producer_pacing.py "$bin" \
  "$out/pilot-hybrid-25us" --arm hybrid --spin-ns 25000 \
  --pairs 30 --seed 817294 --phase pilot
python3 -B benchmarks/cpu-workloads/producer_pacing.py "$bin" \
  "$out/held-out-hybrid-25us" --arm hybrid --spin-ns 25000 \
  --pairs 30 --seed 912743 --phase held-out
```

The runner retains every process receipt and reports paired p99-lag and
producer-thread CPU differences with process-level bootstrap intervals when
at least 30 pairs complete. It also reports how many pairs passed both
existing development capture gates. A pilot does not establish a performance
claim; the held-out comparison must preserve the fixture, planned deadlines,
order, one-attempt behavior, and original scorer gates.

`producer_matrix.py` preserves frozen offers across counterbalanced pairs and
records host context before and after each block. It supports sparse,
periodic, bursty, and saturated arrivals; TS-only, VES-only, mixed, and
affine-chase work; warm/cold cache preparation; sibling load and placement;
timer slack; demand/next prefetch; pacing; instrumentation; and traced versus
untraced runs. Use `--phase pilot` and `--phase held-out` to label independent
seed blocks. `--comparison measurement` adds timer-only and descriptor-only
probe arms beside full runtime. These probes are diagnostic and do not run
the runtime scorer, so scorer gates and throughput are not applicable to
those two arms. Keep every output directory, including failed attempts.
`--placement busy-sibling` runs TS work on the foreground CPU's SMT sibling;
`reserved-core` leaves that sibling unassigned to the replay; and
`equal-capacity` pins a parked sibling thread for both arms.

## Reproduce

From the repository root, build and install the product with the supported
liburing version available on the host. The runtime also checks the running
kernel's io_uring capabilities. Python 3 and Linux CPU topology in sysfs
are required to drive the fixture.

```sh
out=$(mktemp -d)
cmake --preset gcc -B "$out/product" -DBUILD_TESTING=OFF \
  -DSCHED_FLOW_BUILD_URING=ON \
  -DSCHED_FLOW_LIBURING_VERSION="$(pkg-config --modversion liburing)"
cmake --build "$out/product" --parallel 3
cmake --install "$out/product" --prefix "$out/prefix"
cmake -S benchmarks/cpu-workloads -B "$out/consumer" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$out/prefix"
cmake --build "$out/consumer"
bin="$out/consumer/sched-flow-cpu-workloads"
driver=benchmarks/cpu-workloads/cpu_workloads.py

python3 -B "$driver" generate --workload mixed > "$out/mixed.ledger.json"
for admission in observe fixed; do
  python3 -B "$driver" replay "$out/mixed.ledger.json" "$bin" \
    --admission "$admission" > "$out/$admission.json"
done
python3 -B "$driver" compare "$out/mixed.ledger.json" \
  "$out/observe.json" "$out/fixed.json"
python3 -B "$driver" replay "$out/mixed.ledger.json" "$bin" \
  --prefetch next > "$out/next.json"
python3 -B "$driver" compare "$out/mixed.ledger.json" \
  "$out/observe.json" "$out/next.json"

# Negative accounting control: keep the first accepted TS offer unfinished at
# cutoff, continue trying later offers, then deliberately omit the tail.
python3 -B "$driver" replay "$out/mixed.ledger.json" "$bin" \
  --pause-cpu-until-ns 82000000 --hold-after 4 > "$out/delayed.json"
python3 -B "$driver" check "$out/mixed.ledger.json" "$out/delayed.json"

SCHED_FLOW_CPU_WORKLOADS_BINARY="$bin" python3 -B -m unittest discover -s benchmarks
```

By default the driver selects an online CPU in the current affinity mask
and an allowed CPU on a separate physical core for the ledger producer.
For a paired sibling replay, choose CPUs from your actual allowed topology.
For example, on a host where CPUs 0 and 8 are siblings and CPU 1 belongs
to a separate core:

```sh
for load in parked sibling-ts; do
  python3 -B "$driver" replay "$out/mixed.ledger.json" "$bin" \
    --cpu 0 --producer-cpu 1 --sibling-cpu 8 --load "$load" \
    > "$out/$load.json"
done
python3 -B "$driver" compare "$out/mixed.ledger.json" \
  "$out/parked.json" "$out/sibling-ts.json"
```

The default 4,096-element table is 16 KiB. For a chase-only cache-size
variant, use a table strictly larger than the selected CPU's reported
last-level cache. This example uses a 128 MiB table, the fixture's hard
upper limit; graph creation temporarily needs another 128 MiB for the
permutation. Omit `--size exceeds-llc` for a fitting size. If the required
size class cannot be established within the bound, the driver exits 2.

```sh
python3 -B "$driver" generate --table-elements 33554432 --count 4 \
  > "$out/large.ledger.json"
for cache in cold warm; do
  python3 -B "$driver" replay "$out/large.ledger.json" "$bin" \
    --size exceeds-llc --cache "$cache" > "$out/large-$cache.json"
done
python3 -B "$driver" compare "$out/large.ledger.json" \
  "$out/large-cold.json" "$out/large-warm.json"
```

## Work and accounting

- The independent ledger contains intended time, deadline, class and start
  positions per ID. The native runner builds a seeded permutation and its
  successor table, walks and checks the entire cycle, then derives each
  expected endpoint by indexing the permutation at `position + hops` modulo
  table length. Every chain performs dependent `next[index]` reads. `chase`
  uses registered `probe_u32` (AVX2, split, temporal); `mixed` alternates
  real managed CPU task callbacks and registered VES dispatches with the
  same operand layout and operation size. Each offer has its own output
  slice. The runner checks every admitted output and verifies that rejected
  and unsubmitted slices remain untouched. Minimum geometry is one hop and
  one chain; the bounds are 64 hops, 8 chains and 256 offers.
- The runtime uses one caller-driven CPU worker, one active CPU permit and
  one managed frontier slot shared between TS and VES. Each offer is one
  managed node. TS and VES are ledger classes, both using runtime CPU class
  0. `observe` is the documented default, and `fixed` uses the startup API
  with root/class rates of 1,000,000 modeled units per second in each of
  the four dimensions and bursts `{514, 257, 64, 64}`. Only registered
  segments are charged. `demand` and `next` select explicit registered
  probe settings. Dispatch charges are upper bounds for eight lanes per
  segment, including when fewer chains run; they are not observed hardware
  accesses. `next` requires at least two hops.
- `warm` reads one word per cache line before replay. `cold` checks the
  pinned CPU's CLFLUSH support and flushes the table's lines once before
  replay. This prepares the **table** at startup; later offers can reuse its
  lines. The size class describes table bytes versus reported LLC capacity,
  and warm preparation above LLC does not make the entire table resident.
  The fixture does not measure per-offer cache residency or DRAM traffic.
  `check` and `compare` rebuild the seeded graph from the ledger to verify
  the graph fingerprint, completed endpoints and exact warm-prime sum.
  Cold runs must report a zero prime sum. These checks happen outside the
  native replay window and use a temporary permutation of up to 128 MiB.
- The producer makes one attempt per reached offer, sleeping to absolute
  times irrespective of previous completions. Deadlines are accounting
  targets, not cancellation requests. Cutoff stays fixed while accepted
  work drains. The receipt contains one disposition per ledger ID and exact
  post-drain offer counters. Runtime trace boundaries include acceptance,
  readiness, per-segment eligibility/dispatch/execution, terminal outcome,
  release of runtime references and delivery. The cutoff summaries reuse
  the scan evaluator and retain rejected offers, late work, missing
  submissions, unfinished age and separate TS/VES distributions. Stage
  elapsed time includes any gaps between segments; their summed execution
  time is reported separately. Trace loss invalidates timing evidence.
  `check` rejects disposition fields the CPU runner cannot emit, including
  expiry, and requires missing trace boundaries to be covered by loss on
  their own lane.
- The fixture confirms reciprocal sysfs sibling topology, effective
  affinity and CPU residency samples before and after the replay; the
  pinned caller drives CPU, I/O and retirement. Foreground CPU IDs are
  sampled around drive turns, producer IDs at attempts, and sibling IDs
  at batches. Migration counts are observed sample transitions, not
  scheduler-event counters. The sibling, if enabled, is one separate
  process-owned thread with a private checked dependent walk. `parked`
  sleeps on the same logical CPU that `sibling-ts` loads continuously with
  bounded batches until the cutoff plus 1 ms. The latter requires at least
  80% thread CPU time over the peer interval and coverage of all observed
  foreground execution intervals. That checks the fixture load over the
  interval; it does not prove simultaneous execution at every instant.
  The external thread does not own a managed permit and affinity does not
  reserve the core.

`compare` requires matching ledger bytes, topology, work and controls and
one explicit mode change. It reports equal completed IDs and values both
at cutoff and after drain. A capture gate can still fail due to producer
lag, loss, or omissions. An unexercised class or sibling mode is
`inconclusive`. Unsupported preconditions, integrated SMT pairing,
throughput and the unexercised adaptive controller return `unsupported`
(exit 2) without a score. No PMU traffic, quiet-core isolation,
or performance improvement is implied by a development receipt.

## Integrated SMT development comparison

Build the source-tree-only replay target with the native runtime and tests
enabled. Choose an allowed SMT pair and a coordinator CPU on a separate
physical core. CPU IDs below are examples.

    cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15
    cmake --build --preset gcc --target sched-flow-smt-replay
    python3 benchmarks/cpu-workloads/smt_trials.py run \
      build/gcc/tests/runtime/sched-flow-smt-replay \
      --cpu 0 --sibling-cpu 8 --coordinator-cpu 1 > pair.json
    python3 benchmarks/cpu-workloads/smt_trials.py audit pair.json

Both fresh processes use four runtime-owned agents and receive the same eight
temporal AVX2 affine offers. The first dispatches wait at a common start gate
while the coordinator queues the rest and samples the sole core account.
The fixed arm must hold one permit. The candidate must hold two on distinct
siblings. The coordinator releases the gate and the fixture checks every
output and waits until all work and both workers retire.

The pair receipt includes the binary digest, boot identity, effective CPU and
cache topology, observed role placement, backing sizes, permit sample, and
all offer, execution and drain clocks. The audit derives the contrast only
when both arms exercise it and these inputs match. A valid audit yields
"development-observed". This field is suitable for checking that the
integrated fixture can exercise the requested contrast in development
preflight. The start gate deliberately creates a short saturated episode.
The receipt carries no release score, continuous-load claim, calibration
result, or held-out cohort. The general CPU replay and release sample planner
have separate input and support contracts.

## Native allocation workload development smoke

The optional `sched-flow-saturated-smt` target accepts the workloads
`allocation-system` and `allocation-fixed-fallback`, with footprint 0. Both
execute the same sequence of 16-byte allocations, two-word writes and reads,
and frees in each native TS or VES task. `STEPS` is the number of allocation cycles per
task. Allocation failures and incorrect results invalidate the task. The fixed
profile requires `fixed_available()` and can still fall back to the system
allocator. Each core reports successful allocations by slab, extent, and system
origin, plus failed allocation attempts; counts include warmup and drain tasks.
The system count in the fixed profile identifies fallback. Provenance lookup
and per-task counting add overhead to these development captures, so do not
use their timing for qualification measurements. These workloads
have distinct identities and are development-only, not release audit inputs.

For example, after building with `SCHED_FLOW_BUILD_URING=ON` and
`SCHED_FLOW_BUILD_SATURATED_SMT=ON`, run each profile with identical inputs:

    sched-flow-saturated-smt 1 fixed2 50 0 1 32 allocation-system 0 42
    sched-flow-saturated-smt 1 fixed2 50 0 1 32 allocation-fixed-fallback 0 42

The runner requires available sibling CPUs and a working native provider; it
returns 77 when the provider or topology is unsupported. A smoke run does not
establish sustained saturation or performance.

## Adaptive prefetch investigation

The `adaptive-next` replay profile uses the runtime's opt-in controller
with the same registered next-address probe as `next`. The development
profile observes 10 ms windows, needs at least three samples per usable
window, and starts with registered next-address prefetch. It uses 30 ms
dwell, a 70 ms trial limit, 2 µs service regression and improvement
thresholds, and a 100 µs queue growth threshold. The capture retains
closed-window observations, observed policy changes, and dispatch
counts by probe variant. A capture without a usable window is
inconclusive. Each probe must retain one variant across its segments.

```sh
driver=benchmarks/cpu-workloads/cpu_workloads.py
python3 -B "$driver" generate --count 96 --spacing-ns 1500000 \
  --window-ns 160000000 --seed 50501 > "$out/probe.json"
for mode in next adaptive-next; do
  flock /tmp/sched-flow-performance.lock python3 -B "$driver" replay \
    "$out/probe.json" "$binary" --prefetch "$mode" > "$out/$mode.json"
done
python3 -B "$driver" compare "$out/probe.json" "$out/next.json" \
  "$out/adaptive-next.json" --allow-adaptive-prefetch
```

This checks useful work and capture eligibility at one workload shape.
An independent paired cohort is required for a performance decision.
The default replay selection remains demand-only. The ordinary receipt
validator and release scorer continue to use the fixed-policy modes.

For a counterbalanced comparison, freeze a distinct seed block in the
existing paired research driver. The adaptive design uses a denser
mixed workload so the VES probes can supply multiple samples per
controller window. Once the native binary is built, run:

```sh
lab=/path/to/new/adaptive-experiment
mkdir "$lab"
pin=$(python3 -B benchmarks/paired-score/research_baseline.py \
  "$binary" "$lab/design" --compiler-record "$toolchain_record" \
  --seed-base 50600 --adaptive-prefetch)
python3 -B benchmarks/paired-score/research.py "$lab/design/config.json" \
  --config-sha256 "$pin" --mode measurement --out "$lab/evidence"
```

Qualification and calibration use the first ledger. The other 16
ledgers supply the paired evaluation in balanced order. Each adaptive
arm must provide at least one usable controller window. The report
retains observed probe variants and can distinguish policy observation
from a switch to demand-only execution. Adaptive evidence remains a
development result even when the comparison passes.

Use `--table-elements` to choose another working set. The generator
classifies it against the discovered cache. Add `--sibling-load` to
apply the existing continuous TS interference fixture to both arms.
The capture audit checks the sibling's effective placement, CPU use
and overlap with useful probe execution. Keep uncontended and
sibling-load comparisons in separate seed blocks and evidence
directories. These profiles characterize SMT interference under
controlled load. Use pressure and reclaim fixtures for physical
memory pressure experiments.
