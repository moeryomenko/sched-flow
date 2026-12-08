# Memory hierarchy and independent access chains

Build `sched-flow-memory-hierarchy` in the installed-package CPU workload
project. Generate a workload matrix from the effective CPU topology, or pass
a previously retained manifest with `--hardware`. Plan generation performs
no measurements.

```sh
python3 -B benchmarks/cpu-workloads/memory_sweep.py --max-bytes 134217728 > matrix.json
jq '.cache_boundaries_bytes, .cases[0]' matrix.json
```

For each selected case, pass `kernel bytes seed rounds chains cpu` to the
binary, in that order. The kernel checks CPU affinity and validates the data
or the pointer-chain endpoints. For an implementation smoke, run:

```sh
SCHED_FLOW_MEMORY_HIERARCHY_BINARY=/path/to/sched-flow-memory-hierarchy \
  python3 -B -m unittest discover -s benchmarks -p test_memory_hierarchy.py
```

The plan brackets discovered data and unified caches and allows a cap of
2 GiB on the timed footprint. The generator sizes gather, scatter and random
read to include all timed arrays. Graph construction and validation use
temporary workspace, so peak process memory can exceed the timed footprint.
The pointer chase uses deterministic starts spaced around a common cycle.
Each cursor's next address depends on its own previous load. Within a
footprint, the matrix holds total chase accesses constant across the six
chain counts. The budget covers a full cycle plus a tail, including the
gap from the final start back to the first, so nominal cache-boundary
cases actually touch the full data array during timing.

The timed pass includes useful kernel work and loop bookkeeping. Setup and
endpoint verification are outside the measured interval. The result gives
wall time, thread CPU time, and thread page faults. A result is one fresh
process observation. Access units count algorithmic work and do not estimate
physical memory traffic. Multi-chain goodput reflects the observed benefit
of exposing independent accesses. It does not measure the number of
simultaneously outstanding loads.

Run selected cases through the host measurement lock with the sweep runner.
Record the matrix and binary hashes before the run. Each selected case is
executed in a fresh process in deterministic shuffled order per repetition.

```sh
python3 -B benchmarks/cpu-workloads/memory_sweep_run.py matrix.json "$binary" \
  --plan-sha256 "$matrix_sha256" --binary-sha256 "$binary_sha256" \
  --mode qualification --case 0 --case 5 --case 6 --repetitions 2 \
  --out /path/to/new-evidence-directory
```

The runner checks permitted placement, cache topology, workload accounting
and environment drift. It retains the frozen matrix, raw output, stderr,
resource snapshots and artifact hashes. Use `--mode diagnostic` with
`--profiler` and `--profiler-sha256` for opt-in native counters.
Unpaired sweep receipts leave statistical evaluation `NOT_RUN`.

For a paired comparison, select two chase cases with equal byte footprint,
seed, CPU, and total accesses, and distinct chain counts. The first
`--case` is the fixed arm. Use `--mode measurement --paired` and 6–32
even repetitions. The runner records the design before qualification,
qualifies each arm with the plan seed, and uses matched incrementing seeds
for evaluation. Arm order alternates from a seeded first order.
The existing paired scorer's exact sign interval evaluates the candidate
to fixed timed access-throughput ratio against a 0.98 minimum. Each pair
contributes one effect. The report retains missing pair status and does
not classify workload correctness or release suitability by throughput.

Use `--mode diagnostic --phase-counters` for counters on the kernel
thread. Collection starts after data preparation and stops before the
correctness oracle. Each event has its own enable and disable operations,
so its interval includes the adjacent timer calls and can include some
counter-control overhead. The receipt includes Linux running and enabled
times and normalizes available counts by verified access units.

For an interference run, pass `--peer-cpu CPU` with a distinct permitted
logical CPU. Use the discovered sibling and core relationships to select
placement. A second worker executes the same kernel and geometry with a
distinct deterministic seed and its own data. Both workers synchronize
after preparation and wait for both timed intervals to finish before
validating results. The receipt gives each worker's timing and access
count and the measured overlap. The runner rejects captures with zero
overlap. The raw overlap is important for short or imbalanced kernels.
Pass one case with `--paired --peer-cpu CPU` in measurement mode to pair
isolated and shared runs. The shared arm must overlap at least 90% of the
shorter worker's timed window. The scorer compares primary-worker access
throughput in the shared arm with the same worker's isolated throughput.
The receipt retains the peer's measurements for inspection. Run a separate
paired comparison for each placement. The paired chain-count comparison
uses two cases with one worker in each arm.

The standalone native collector covers the whole subprocess, including graph
construction and validation. Whole-command counters must retain that scope.
Pass `--mode diagnostic --record-event ibs_op//` to request IBS on hosts
that advertise that event. Event names can be repeated to request additional
events. The runner records only the selected logical CPUs, including the
peer if present. The recording can still include unrelated work and fixture
setup. Use workload and interval filtering before attributing samples to a
kernel. The receipt preserves any recording and identifies dropped events.
On the local host, the IBS event was rejected with an invalid-argument
error and perf reported a separate system-wide permission failure. The
receipt is `UNSUPPORTED` and contains no attributed IBS samples.

## Prefetch distance and independent chains

Generate the usual hardware-derived matrix with `--include-prefetch`
to add two chase profiles alongside demand-only cases. The next-address
profile hints the next address after the current load reveals it. The
fixed-distance lookahead profile hints an already known cursor from
another interleaved chain. The distance is measured in scheduled
loads, from one up to one fewer than the number of chains. A single
dependent chain supports next-address prefetch only.

```sh
python3 -B benchmarks/cpu-workloads/memory_sweep.py \
  --max-bytes 134217728 --seed 51100 --include-prefetch > "$matrix"
```

For a paired experiment, select two chase cases with the same footprint,
chain count, access count, CPU and seed, and different prefetch
profiles. Use the existing paired runner, which validates matching
endpoints for qualification and each independent pair. It reports the
timed access-throughput ratio with the frozen exact sign interval.
Use a separate diagnostic capture with phase counters for instruction
and cache event evidence, or attach a peer to measure the effect of
competing memory access. A prefetch hint is neither a demand load nor
proof that a cache line arrived.
