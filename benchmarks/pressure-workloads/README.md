# Native development pressure workloads

These are standalone Linux x86-64 consumers of the installed
`sched_flow::runtime` package. They implement bounded development fixtures
for the cancellation, memory and shutdown rows of §§33 and 35.6.
The inputs and results are for fixture correctness; there is no release
baseline, held-out cohort, or latency verdict.

## Build and replay

Choose a CPU from the process's allowed CPU list and use a clean output
directory. This requires CMake 4.4+, Ninja, C++23, exact installed liburing
and working io_uring for cancellation and shutdown. Memory uses the product's
account and sampler without starting an execution runtime.

```sh
cpu=0
out=$(mktemp -d)
cmake --preset gcc -B "$out/product" -DBUILD_TESTING=OFF \
  -DSCHED_FLOW_BUILD_URING=ON \
  -DSCHED_FLOW_LIBURING_VERSION="$(pkg-config --modversion liburing)"
cmake --build "$out/product" --parallel 3
cmake --install "$out/product" --prefix "$out/staging"
mv "$out/staging" "$out/prefix"
cmake -S benchmarks/pressure-workloads -B "$out/consumer" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$out/prefix"
cmake --build "$out/consumer"
fixture=benchmarks/pressure-workloads/workloads.py
binary="$out/consumer/sched-flow-pressure"

python3 -B "$fixture" generate cancel --seed 2021 > "$out/cancel.trace.json"
python3 -B "$fixture" replay "$out/cancel.trace.json" "$binary" --cpu "$cpu" \
  > "$out/cancel.run.json"

SCHED_FLOW_PRESSURE_BINARY="$binary" \
  python3 -B -m unittest discover -s benchmarks -p test_pressure_workloads.py -v
```

`generate` accepts only development seeds 2000–2099. `replay` validates the
ledger before starting the subprocess, imposes a 12 s wall-clock backstop,
and hashes the exact input bytes. Keep trace and run together. Each
planned ID has one authoritative disposition, including offers not reached
before the cutoff. The report retains actual offer and decision timestamps
and, for managed work, observed acceptance/retirement/delivery and runtime
offer ID. The summary counts accepted work still awaiting delivery at cutoff
and reports the oldest age relative to intended arrival; a later drain does
not turn it into in-window work. Missing, duplicate or unmatched records,
and runtime trace loss, invalidate the capture. `evaluate.py` is the scan /
calibration scorer and does not score these fixtures.

## Fixtures and controls

- **`cancel`**: Nine 20 ms frames, three of each phase in seeded order.
  The ledger fixes the target and background offer offsets, stop jitter
  and FILE payload byte. The caller-driven runtime restricts the child
  process to the selected CPU. Each target attempts a real 64-byte
  positional write to a private, pre-sized memfd. Idle means the token
  was stopped before any managed slot was owned. Queued means the runtime
  accepted the flow and owned its slot but the driver had not started the
  FILE path. Committed means the driver saw the SQ commitment and held the
  target's device permit; there was no observed target CQE until after the
  request. The kernel may have written before the request. The report
  separates the request timestamp, target CQE, native callback retirement,
  FLOW release, delivery, and final payload return. Reads through an
  independently owned duplicate verify observed prefix bytes against the
  reported effect and descriptor cleanup. The managed interface does not
  expose a separate cancel-command acknowledgement. A successful target
  write racing stop is an effect, even when cancellation was requested.
  Background CPU offers retain their original offsets; the single live
  managed slot can reject them. `--cutoff-ns 6000000` with seed 2021
  censors the first committed target, which settles after cutoff.
- **`memory`**: Eight independent 512 KiB reuse units in one private
  4 MiB mapping, with a fixed 3 MiB root charge cap. The ramp holds up to
  six real leases, rejects two extra demands, returns two units, accepts
  the two earlier rejects as new offers, then returns all units. Successful
  materialization touches every page. Return checks that the unit is idle
  before discarding its pages; even on cutoff, all leases are returned
  before unmap. `mapped_bytes` is the exact tracked extent; resident bytes
  are an independent `mincore` sample. Process RSS is sampled from
  `smaps_rollup`; the incremental peak is relative to the first sample.
  Fault counters are process totals, reclaim/compaction stalls are host-wide
  read-only context, and PMU counters are sampler-thread totals with
  enabled/running/scaled values. The LLC fill estimate uses scaled LLC
  misses and cache-line size; it is not measured DRAM traffic. Unavailable
  observations are JSON `null`. `--no-observers` tests that path explicitly
  and still measures exact charge and allocated extent.
- **`shutdown`**: A separate producer makes 24 offers at fixed 3 ms
  offsets while the coordinator seals the runtime in drain mode.
  `--seal-ns` selects 12000000, 21000000 (default), or 30000000.
  Offers are `pre` if the decision returned before the seal call,
  `post` if admission began after the seal returned, or `overlap` if
  their interval intersects that seal call. The actual `roots_sealed`
  rejection code is retained. The bounded callback hold exercises a
  real application obligation, with the held lease and runtime backing
  live across the seal. `--timeout-control` waits 5 ms without releasing
  the callback, then records an incomplete shutdown snapshot before
  releasing it. Both paths wait at most another 500 ms for the
  `when_quiescent` observer; the subprocess backstop also bounds native
  join. Join is distinct from quiescence. The independently held arena
  remains charged after runtime join and is reclaimed only after its
  lease returns on the maintenance path.

There are no install targets. The fixtures do not change cgroup settings,
request elevated permissions, or induce host-wide memory pressure.
