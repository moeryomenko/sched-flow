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
