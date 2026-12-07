# Bounded pressure fixture

Build separately against an installed candidate package:

```sh
cmake -S benchmarks/memory -B /tmp/sched-flow-pressure -G Ninja \
  -DSCHED_FLOW_MEMORY_PRESSURE_BENCH=ON -DCMAKE_PREFIX_PATH=<install-prefix>
cmake --build /tmp/sched-flow-pressure --target sched-flow-memory-pressure
/tmp/sched-flow-pressure/sched-flow-memory-pressure system
/tmp/sched-flow-pressure/sched-flow-memory-pressure fixed
python3 benchmarks/memory/pressure_test.py /tmp/sched-flow-pressure/sched-flow-memory-pressure
```

Both modes run the same deterministic schedule: allocate and touch eight 128 KiB
blocks, release alternating blocks, invoke fixed extent pressure relief, verify
all surviving bytes, refill, verify, and release. Requested live workload is
capped at 1 MiB; this does not bound allocator metadata, reserved address space,
RSS, or other process allocations. The fixed resource may fall back to system
allocation. The output counts slab, extent, and system origins separately;
their sum equals successful allocations and system counts in fixed mode are
fallbacks. Origin lookup adds capture overhead. A 2 MiB
extent is requested and relief inspects at most 512 pages. Pressure fields are
null when unavailable or in system mode; advised pages are not measured RSS
reduction. Failures are counted, not treated as successful allocations. No
host pressure, cgroup, or system configuration is changed. This short fixture
is a correctness smoke test, not a performance or release measurement.
