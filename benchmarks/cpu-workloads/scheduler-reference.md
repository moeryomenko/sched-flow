# Optional oneTBB task-scheduler reference

Configure the existing standalone CPU benchmark build with an exact
installed oneTBB version.

```sh
cmake -S benchmarks/cpu-workloads -B "$cpu_build" -G Ninja \
  -DCMAKE_PREFIX_PATH="$prefix" \
  -DSCHED_FLOW_TBB_REFERENCE_VERSION="$(pkg-config --modversion tbb)"
cmake --build "$cpu_build" --target \
  sched-flow-scheduler-sched-flow sched-flow-scheduler-onetbb --parallel 2
```

Both arms run one outstanding independent integer task per submitter
in a closed loop. Both have the same maximum worker count and are
confined to the same inherited CPU mask. The producer waits for
completion without running the body. The Sched-Flow arm uses
`schedule` and `sync_wait`. The oneTBB arm uses an arena with zero
master reservations, `enqueue`, and an external condition-variable
wait. These choices include the respective completion and wakeup
mechanisms in elapsed time. The workload has no ordering, dependency,
open-loop arrival, or cancellation requirement.

Use the same pinned design and runner described in
[allocator-reference.md](../memory/allocator-reference.md), with
`"component": "scheduler"`, `scheduler` as the arm identity
key, and `"onetbb"` as the external arm. In this design `rounds`
means independent tasks per submitter. The runner independently
recomputes the full useful-work witness.
