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
not time bounded. An idle owner must be scheduled to collect: ownership transfer
and collection by a successor are deferred to M08.

The directory shared guard protects the record through publication. Lock order
is directory guard before slab mutex. Removal takes the directory exclusively
without holding a slab mutex and waits for existing guards. A heap may be
destroyed only after producers and the owner have quiesced, all allocations
have been freed and collected, and outstanding is zero. Its destructor removes
the directory entries before record or backing storage destruction. These are
caller preconditions; destruction concurrent with a new producer is invalid.
Address reuse after removal also requires that no stale pointer can be used.
The current heap does not implement retirement or adoption. M08 must establish
exclusive ownership transfer, prevent new allocation on the old owner, preserve
the endpoint and its backing storage, and prove quiescence before reclamation.
