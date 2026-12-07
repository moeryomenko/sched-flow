# Remote free synchronization

A slab record is the stable publication endpoint. A producer must destroy the
object first and hold a directory lookup guard until publication completes. The
caller must provide a live allocation and free it exactly once. Publication
constructs the intrusive node and links it into the pending list while holding
the slab mutex; the link is its linearization point. The mutex unlock releases
those writes and a subsequent collector lock acquires them. No allocation is
needed to publish. The producer changes only the pending list and block storage;
it never changes owner-exclusive fields or counters.

Only the current exclusive owner calls `collect_remote`. Under the same mutex,
it removes each pending node and makes it available on the owner free list;
that transfer is the collection linearization point. It also decrements the
owner-only outstanding count. The mutex serializes producers and collection,
so no compare-and-swap or ABA-sensitive operation occurs. An allocation is
not reusable until collected. A producer delayed before publication retains a
live allocation counted as outstanding, so collection cannot make it reusable.
Publication appends to a FIFO, so later producers cannot overtake an older
pending block. Repeated calls scan records round-robin. Each call examines at most
`max_slabs` records and transfers at most `max_blocks` blocks; mutex waiting is
not time bounded. An idle owner must be scheduled to collect; scheduling maintenance is deferred to M11.

The directory shared guard protects the record through publication. Lock order
is directory guard before slab mutex. Removal takes the directory exclusively
without holding a slab mutex and waits for existing guards. The caller owns a stable `worker_heap_control` and keeps it, the directory,
slab records and reservation alive beyond worker shutdown. A worker-exclusive
handle retires only after its owner operations quiesce. Retirement invalidates
the handle and releases ownership under the control mutex. A new handle claims
that mutex, so competing adoptions have one winner. The mutex synchronizes the
old owner's local state with the successor; slab addresses and remote endpoints
never move. The successor may collect publications made before or after
retirement. No staging or transfer references exist in this implementation.

A retired control can begin reclamation only after all outstanding blocks are
collected or freed locally. Outstanding includes pending nodes and producers
that have not yet published, so zero excludes both. Once reclamation starts,
adoption is disabled. `try_erase` acquires the directory exclusively and may
defer removal while any lookup guard exists. It holds no slab mutex. Repeated
calls finish removal if there are multiple records. The backing and control can
be destroyed only after removal, all producers and guards quiesce, and no stale
allocation address can be used. The destructor enforces zero outstanding blocks
and removes remaining entries; callers must keep it alive across late frees.
