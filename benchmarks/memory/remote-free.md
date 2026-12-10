# Remote-free contention fixture

Build the installed-package memory fixtures with
`SCHED_FLOW_MEMORY_SCHEDULER_BENCH=ON`, then build the
`sched-flow-memory-remote-free` target. Use logical CPUs from the
effective affinity mask.

```sh
flock /tmp/sched-flow-performance.lock \
  /tmp/sched-flow-pressure/sched-flow-memory-remote-free \
  ring continuous 128 2 "$CPU_LIST"
```

The fixture runs the existing worker allocator and verifies allocation,
payload, free and owner collection counts. Local mode frees on the
allocating thread. Ring mode frees each owner's objects on the next
worker. Many-to-one distributes one owner's returns across other free
threads. One-to-many uses a single thread to return objects to several
owners. The fan-in and fan-out profiles have different total operation
counts at the same worker count.

Continuous mode offers eight objects per allocating owner each round.
Bursty mode offers 64 objects every eight rounds. Allocation, return,
and collection are separated by barriers. Producer cost is time
inside the free call. Owner cost includes the bounded slab scan needed
to collect that batch. The maximum measured age is an upper bound
from before the earliest free call to the end of the drain. The
fixture rejects any batch with incomplete remote return
accounting.

Append `adaptive` to use the adaptive worker cache with the same remote
traffic and exact collection check. This mode reports owner collection time
for adaptive slab draining and credit accounting.

Append `retire-pending` to a ring command to leave owner zero's last
active batch pending at retirement. A separate successor binds the
same resource, drains the exact batch, and checks for extra pending
returns. Its receipt includes separate placement, collection time,
and an enqueue-to-drain age upper bound that includes retirement and
successor startup. The main wall time describes the original worker
cohort.

Use the paired runner for topology and traffic comparisons.

```sh
bin=/tmp/sched-flow-pressure/sched-flow-memory-remote-free
digest=$(sha256sum "$bin" | cut -d' ' -f1)
python3 -B benchmarks/memory/remote_free_run.py "$bin" \
  --binary-sha256 "$digest" --case sibling-local-vs-ring \
  --mode measurement --out /tmp/remote-free-sibling
```

The runner discovers and freezes placement, checks every owner's exact
allocation, free and drain counts, and uses separate qualification
captures before counterbalanced pairs. It compares throughput and, when
both arms publish to remote queues, the oldest sampled age upper
bound. Select `separate-local-vs-ring` for separate physical cores,
or use `ring-burst`, `fan-in-burst`, and `fan-out-burst` for the
traffic comparisons. The two retirement cases use qualification mode.
