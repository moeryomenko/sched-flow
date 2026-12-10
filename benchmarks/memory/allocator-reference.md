# Optional allocator references

Build the matched allocator fixture against the installed package.
Supply the exact pkg-config version of each optional reference.

```sh
cmake -S benchmarks/memory -B /tmp/sched-flow-comparative -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$prefix" -DSCHED_FLOW_MEMORY_ALLOCATOR_REFERENCE=ON \
  -DSCHED_FLOW_JEMALLOC_REFERENCE_VERSION="$(pkg-config --modversion jemalloc)" \
  -DSCHED_FLOW_TCMALLOC_REFERENCE_VERSION="$(pkg-config --modversion libtcmalloc)"
cmake --build /tmp/sched-flow-comparative --parallel 2
```

Omit either version to omit its standalone executable. Each binary
runs the same deterministic allocate, touch, verify and free sequence
on the same CPUs, with at most 32 live objects per worker. The optional
`free_mode` design field accepts `local` (the default) or `ring`. Both
modes synchronize after allocating and initializing each batch and again
after validating and freeing it. In ring mode the next worker frees the
batch. Ring mode requires at least two workers. `ROUNDS` is capped at
2,000,000. The fixture checks its cooperative 10-second deadline after each
batch and after joining the workers. Use the runner's process
timeout or GNU `timeout` to contain allocator calls that never return.

The output reports process CPU time and nearest-rank p99 allocation and
deallocation latency from every 1,024th call, with the sample count and
interval. It reads peak and current RSS after the workers finish and before
allocating or sorting the aggregate latency arrays. Both RSS fields describe
the whole process, including worker stacks, sample buffers, allocator metadata,
and other benchmark allocations.

Keep earlier results in a separate historical series. Earlier local runs
omitted both barriers, and earlier RSS readings included latency aggregation.
Changes in throughput and RSS across this boundary reflect the changed
workload and measurement point. Within the corrected workload, ring/local
differences include remote ownership, cache coherence, synchronization, and
allocator behavior.

The native adapter accepts an optional final `local` or `ring` argument
after `CPU_LIST`; omitting it preserves the local-free workload. For example,
`allocator-reference 100000 12 4 2,3,4,5 ring` selects four-worker ring
frees. The comparison runner freezes `free_mode` into its design and validates
the freeing worker's owner-derived payload witness for every receipt.

Pin the binaries and reference library in a design JSON with
`schema_version`, `rounds`, `workers`, `seed`, `repetitions` and
`arms`. Each arm declares `allocator`, `version`, `path`, and
`sha256`. Use `sched-flow` and `installed-package` for the first
arm. For the second arm, use `jemalloc` or `tcmalloc` with its exact
version and a `library` object containing the shared object's path
and SHA256. A native qualification receipt shows the loaded path.
The runner also checks that the actual loaded object matches the pin.

```sh
python3 -B benchmarks/memory/reference_run.py design.json \
  --design-sha256 "$design_sha256" --mode measurement --out /tmp/allocator-pair
```

The runner checks independently recomputed operation counts, bytes
and payload witnesses and uses different seeds for qualification and
measurement. Results apply to this batch-churn workload through the
one shared Sched-Flow resource. Other allocator entry points and
cross-thread ownership patterns need their own equivalent workloads.
