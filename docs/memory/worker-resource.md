# Worker resource

`worker_resource` owns a fixed 16 MiB Linux reservation and 256 slab records. Construction reserves backing and metadata; reservation failure makes `bind` return false, and metadata allocation may throw `std::bad_alloc`. Other platforms expose the same API but binding and allocation fail. It does not fall back to a shared resource. Requests of zero bytes allocate at least one byte. Requests over 4096 bytes, invalid alignments, or exhaustion return null from `try_allocate`; inherited `allocate` throws `std::bad_alloc` on failure. Allocation properties are advisory and currently ignored.

A successful `bind` establishes one exclusive owner session on the calling thread, independent of CPU migration. Competing binds return false, and a thread may bind at most one worker resource at a time. Only that thread may allocate, collect, or retire the session; serialize retirement with its owner operations. The owner must retire before its thread exits. Retire stops local allocation and allows a successor to bind. The resource and all adapters must outlive the session and every allocation, deallocation, and producer. Destroy only after all users have quiesced and the owner has retired. Destruction collects published frees and fails fast if live allocations remain; it never unmaps live allocations.

Any thread may call `deallocate` once for a live allocation after object destruction. The owner returns its own blocks directly; other threads publish remotely. The directory guard protects metadata through publication; its slab mutex provides release/acquire synchronization with collection. Publication linearizes when the block joins the pending list; reuse is possible only after collection. Retiring does not invalidate the directory or outstanding blocks. `collect(max_blocks, max_slabs)` is owner-only and bounds blocks and slab records per call. A successor can collect after retirement; callers must schedule repeated maintenance for progress. Zero budgets do no work. Collection, publication, binding, retirement, and slab refill may block; nonempty local slab allocation performs no global lookup, lock, atomic read-modify-write, syscall, or metadata allocation. Refills may make system calls. Deallocation allocates no metadata. Equality is resource identity. ABI stability is not promised.

## Shared cache budget

Constructing `worker_resource(budget_domain, slot)` opts into a fixed
budget shared with other configured resources. A missing or already
occupied slot throws `std::invalid_argument`; metadata failure can throw
`std::bad_alloc`. When a new slab would exceed the resource's grant,
`try_allocate` returns null. A successful bind can have a zero grant.
Retirement keeps the grant and backing for adoption, including pending
remote frees. Destruction releases the claim after the heap and backing
are gone. See [Cache budgets](cache-budget.md) for sizing and
ownership rules.

## Hosted maintenance

The opt-in `fixed_thread_pool` constructor accepts one distinct, non-null,
unbound `shared_ptr<worker_resource>` per worker. The pool retains these
resources through `join()`. Binding failures throw during construction, after
started workers are joined. Allocation remains owner-only; deallocation may
come from any thread. Keep each resource and all allocations alive until the
last remote deallocation. After join a successor may bind and collect it.

Each opted-in worker collects at most 64 blocks and examines at most 16 slabs
per maintenance turn; when no core permit is free it collects at most eight
blocks and examines four slabs. Both quotas remain positive. A soft one
millisecond deadline is checked between slabs, after at least one collection.
Maintenance runs
after at most 16 dispatches and on an experimental 10 ms soft idle cadence,
subject to operating-system scheduling and time spent in work callbacks. A
core-permit availability snapshot is the only occupancy signal: it cannot
distinguish task and vector work or identify physical siblings. Collection is
performed after releasing the fabric mutex and ledger gate. It does not purge
extents. No allocator operation changes a scheduler permit.

`current_worker_resource()` returns the calling thread's bound worker
resource, or `nullptr` when it is unbound. The pointer is borrowed and valid
only until that thread retires its binding; the call is nonblocking, does not
allocate, and does not throw. Each thread observes only its own binding.
