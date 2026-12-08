# Bounded pressure fixture

Build separately against an installed candidate package.

```sh
cmake -S benchmarks/memory -B /tmp/sched-flow-pressure -G Ninja \
  -DSCHED_FLOW_MEMORY_PRESSURE_BENCH=ON -DCMAKE_PREFIX_PATH=<install-prefix>
cmake --build /tmp/sched-flow-pressure --target sched-flow-memory-pressure
/tmp/sched-flow-pressure/sched-flow-memory-pressure system
/tmp/sched-flow-pressure/sched-flow-memory-pressure fixed
python3 benchmarks/memory/pressure_test.py /tmp/sched-flow-pressure/sched-flow-memory-pressure
python3 -O benchmarks/memory/pressure_test.py /tmp/sched-flow-pressure/sched-flow-memory-pressure
python3 -B -m unittest discover -s benchmarks -p test_memory_pressure_smoke.py
```

Both modes allocate and touch eight 128 KiB blocks, free four interior blocks,
verify the guards, and refill before releasing everything. The 1 MiB ceiling
applies to requested live workload bytes. Allocator metadata, reserved address
space, and RSS can differ.

Allocation provenance counts slab, extent, and system allocations separately.
Their sum equals successful allocations. Fixed mode checks that its live
allocations come from the extent arena. After the interior frees, it inspects
only the touched half of that arena and requires successful advice on all
freed pages. The pass inspects at most 512 base pages. System mode reports null pressure. The fixture
exits 77 with a diagnostic on platforms without Linux extent reclaim. On
Linux, missing reclaim support or failed reclaim fails the check.

This smoke test checks advice and data integrity without creating host pressure
or changing cgroup or system settings. RSS and refault measurements require a
separate controlled experiment.

Use the optional `residency` mode to observe the same four interior
extent ranges through touch, free, page advice and refill.

```sh
flock /tmp/sched-flow-performance.lock \
  /tmp/sched-flow-pressure/sched-flow-memory-pressure fixed residency
flock /tmp/sched-flow-performance.lock \
  /tmp/sched-flow-pressure/sched-flow-memory-pressure adaptive residency
```

The receipt identifies the tracked page count and base-page size.
`mincore` checks residence immediately after touch, after free and
before advice, after advice, and after refilling the exact same
addresses. A null count means that observation was unavailable. The
refill timing includes allocation and the full payload touch. This is
a bounded local reclaim diagnostic. Qualified pressure experiments
also require evidence of a pressure condition.

`reclaim_probe.py` runs the fixture under the shared measurement lock,
pins the binary by SHA256, validates residency and reuse, and records
cgroup counters and PSI before and after the fixture. The optional
`--require-pressure` check requires both an increase in leaf-local
`memory.events.local:high` and an increase in memory PSI stall time,
with no OOM or OOM kill during the observation window. Run in a
dedicated, controlled cgroup for workload attribution. The probe
observes the current cgroup and leaves its configuration alone.

Pass `--cycles N` to the probe for up to 64 bounded reclaim-and-reuse
cycles against one allocator instance. Qualification requires the
expected number of verified cycles. The fixture records process RSS
and PSS from `smaps_rollup` and minor and major faults from
`getrusage` before and after the cycles. These process-wide deltas
have a different scope from the sum of residency drops across cycles.

Add `--concurrent` to the probe to start extent reclaim, a worker
allocation followed by retirement, and a cross-thread free from the
same barrier. Each cycle checks the remote payload and requires all
three worker outcomes. Thread scheduling determines their actual
order. The adaptive arm also requires bounded successor maintenance
to clear outstanding remote and credit accounting. The mode still
requires independently observed cgroup pressure when requested.

## Controlled local cgroup profiles

On hosts with a user systemd manager, run the profile in a dedicated,
automatically collected service. The runner checks the actual cgroup
membership and limits before touching memory. Use a fresh output
directory and unit name per run.

```sh
bin=/tmp/sched-flow-pressure/sched-flow-memory-pressure
digest=$(sha256sum "$bin" | cut -d' ' -f1)
unit=sched-flow-pressure-sudden.service
systemd-run --user --wait --pipe --collect --unit="$unit" \
  -p MemoryHigh=32M -p MemoryMax=96M -p MemorySwapMax=0 \
  -p RuntimeMaxSec=45s -p TimeoutStopSec=3s --working-directory="$PWD" \
  python3 -B benchmarks/memory/reclaim_profiles.py "$bin" \
  --binary-sha256 "$digest" --scope "$unit" --profile sudden \
  --policy fixed --cycles 2 --out /tmp/sched-flow-sudden-evidence
```

Choose `stable`, `increasing`, `sudden`, or `removal`. Each active
stage requires local high events and memory stall time during the
fixture invocation, after the stimulus update. The runner preserves
snapshots before and after the stimulus separately so setup stalls
cannot qualify the workload. It also checks reclaim, reuse and
concurrent worker outcomes in every stage. These are diagnostic
experiments.

The runner measures baseline cgroup charge before it freezes the
stimulus. By default it leaves at least 1 MiB below `memory.high`
before launching the fixture. The fixture's own memory charges can
then cross the threshold. `--headroom-mib` records a different margin
in the frozen configuration. Requalification is required whenever
that margin or the cycle count changes.
