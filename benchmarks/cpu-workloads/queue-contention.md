# Bounded queue contention

The standalone CPU workload build includes `sched-flow-queue-contention`.
It exercises the installed bounded queue with one or more producer and
consumer threads. For each run, choose the queue capacity and the number
of operations per producer. One producer and one consumer represents
SPSC. Multiple producers or consumers exercise the same queue's MPSC,
SPMC and MPMC paths.

```sh
cmake --build "$cpu_build" --target sched-flow-queue-contention --parallel 2
bin="$cpu_build/sched-flow-queue-contention"
flock /tmp/sched-flow-performance.lock "$bin" 1 1 64 100000
flock /tmp/sched-flow-performance.lock "$bin" 4 1 64 25000
flock /tmp/sched-flow-performance.lock "$bin" 1 4 64 100000
flock /tmp/sched-flow-performance.lock "$bin" 4 4 64 25000
```

All examples transfer the same number of unique IDs. The fixture verifies
the entire ID set after timing and checks that the closed queue is empty.
Worker startup and post-run sorting are outside the timed interval. The
timed interval includes retries, worker shutdown, and recording received IDs.
The JSON receipt includes elapsed wall time, process CPU time, and each
worker's completions, busy returns, full or empty returns and retry yields.
Busy returns identify failed lock acquisition. Full and empty returns
count backpressure and lack of work respectively. The queue's capacity
bounds occupancy. Instantaneous occupancy, cache-line movement, and
kernel scheduling delays have no direct measurements in this fixture.

The default invocation inherits the CPU mask and lets Linux place its
threads. Supply `--cpus CPU0,CPU1,...` with producer CPUs first and
consumer CPUs second for verified placement. Repeated IDs deliberately
oversubscribe that logical CPU. With a single consumer, the fixture also
verifies the order of every producer's IDs.
The fixture changes no runtime synchronization or memory ordering.

## Shared counters and false sharing

The queue executable also has three controlled atomic counter modes.
Every worker performs the same number of sequentially consistent
increments. The fixture verifies the final totals after joining the
workers. Shared mode uses one counter. Packed and padded modes use
one counter per worker, with stride based on the discovered data-cache
line size for padded mode. The comparison isolates layout while keeping
the atomic operation and memory ordering constant.

```sh
for layout in counter-shared counter-packed counter-padded; do
  flock /tmp/sched-flow-performance.lock "$bin" "$layout" 4 100000
done
```

Use the same `--cpus` list for every counter layout. The worker records
include initial and final CPU and affinity verification. The counter
report records its stride, detected line size, operation
count and timing. Packed workers may span multiple lines. The fixture
obtains L1 data-cache line size from Linux `sysconf`. On a
heterogeneous host, use a CPU mask with a verified common line size.
The line size or lock-free layout may be unavailable, in which case
the affected command exits with status 77 and a reason.

## Hosted scheduler publication and completion

`sched-flow-scheduler-contention` exercises the installed fixed
thread pool with several simultaneous submitters and bounded capacity.
Each submitter holds at most one synchronous-wait operation and retries
explicit busy or queue-full outcomes. The fixture checks each completion
against its submitted ID.

```sh
cmake --build "$cpu_build" --target sched-flow-scheduler-contention --parallel 2
flock /tmp/sched-flow-performance.lock \
  "$cpu_build/sched-flow-scheduler-contention" 4 2 4 10000
```

Reports include wall and process CPU time, per-submitter busy and
queue-full returns, and sums of accepted-attempt-to-body and
body-to-submitter-wakeup intervals. The first interval includes sender
setup and host scheduling. The second includes receiver completion and
any operating-system runnable delay. Use a host process deadline as well
as the fixture's retry deadline when investigating a stuck executor.

Use `--latency 1` to report nearest-rank p99 from the first attempt for
each operation through receiver wakeup, including busy/full retries.
Samples are preallocated per submitter and aggregated after the timed
interval. The offer pattern remains closed-loop.
Use `--pinned 1` to place the hosted workers on distinct physical cores
within the effective affinity mask.

### Paired counter comparison

Freeze a design file with version, binary digest, placement, layouts
and counts. The example CPU numbers represent two permitted logical
CPUs on different physical cores. Use host topology to select the
placement under study.

```json
{
  "schema_version": 1,
  "binary_sha256": "<queue contention binary digest>",
  "cpus": [2, 6],
  "fixed": "counter-packed",
  "candidate": "counter-padded",
  "updates_per_worker": 100000,
  "repetitions": 8
}
```

```sh
python3 -B benchmarks/cpu-workloads/counter_pair.py design.json "$bin" \
  --design-sha256 "$design_sha256" --mode measurement --out "$evidence"
```

Run the qualification-only mode to check fixture eligibility without
scoring. Measurement uses held-out processes in alternating paired
order and preserves each raw receipt, exact sign interval, and
per-update throughput and process CPU ratings. Each qualifying receipt
must verify the planned layout, CPU placement and full update count.

The hosted scheduler also accepts `--cpus` for submitter placement.
Its pool workers use the inherited process mask.

## Static operation state

The queue fixture also exercises the installed
`try_prepare_static_connection` operation-state reservation. It prepares
an inline sender in bounded, aligned backing, checks the receiver's
operation ID, releases the operation, and verifies that every slot
is idle after join.

```sh
flock /tmp/sched-flow-performance.lock "$bin" operation-state 4 1 100000
flock /tmp/sched-flow-performance.lock "$bin" operation-state 4 4 100000
```

The parameters are workers, slots, and operations per worker. Threads
choose the slot by worker index modulo slot count. This keeps the
work fixed when moving from one shared slot to separate slots. The
receipt includes slot backing bytes and busy reservations per worker.
Use `--cpus` to hold placement constant across comparisons.

The paired runner accepts the same design and pinning procedure for
operation-state reservations. Set `"benchmark": "static-operation-state"`,
replace `updates_per_worker` with `operations_per_worker`, and use slot
counts for `fixed` and `candidate`. The two arms use identical operation
IDs, CPU placement, and backing bytes per slot. The runner compares
operation throughput and CPU time per completion and rejects busy
reservations in an arm with one or more slots per worker.

Use one submitter and `--idle-us` to space submissions after each
completion. This can exercise the pool's wakeup path without a
continuously queued workload. The fixture verifies the requested
idle boundaries and records actual idle time and overshoot per
submitter.

```sh
flock /tmp/sched-flow-performance.lock \
  "$cpu_build/sched-flow-scheduler-contention" 1 1 1 500 --idle-us 500
```

Receipts include process-wide voluntary and involuntary context-switch
counts when available. Run a separate scheduler tracepoint diagnostic
to attribute parks and wakeups to individual workers.

Use the same pinned design for a separate diagnostic capture:

```sh
python3 -B benchmarks/cpu-workloads/counter_pair.py design.json "$bin" \
  --design-sha256 "$design_sha256" --mode diagnostic \
  --profiler "$counter_bin" --profiler-sha256 "$counter_sha256" \
  --out "$diagnostic_evidence"
```

The runner repeats both qualified arms with the native counter collector.
The receipt keeps raw counts, scaling, availability reasons and counters
per verified operation. Counter scope is the whole command, including
setup and validation. Statistical evaluation stays `NOT_RUN`.
