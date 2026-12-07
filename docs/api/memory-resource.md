# Memory resources

`<sched-flow/memory/resource.hpp>` defines the independent resource API in
`sched_flow::memory`. `lifetime`, `domain`, `latency_class`, and
`allocation_properties` are advisory hints; they do not extend lifetimes or
change reclamation. Defaults are unspecified lifetime, general domain, normal
latency and cross-worker use.

`memory_resource::try_allocate` returns null on failure; `allocate` throws
`std::bad_alloc` on failure. Alignment must be a nonzero power of two. A
zero-byte request can succeed and must then be deallocated with the original
size and alignment. `deallocate` accepts a pointer obtained from an equal
resource, with its original size and alignment; it does not allocate. Resource
implementations define thread safety and equivalence. Equal resources must allow
cross-deallocation. Resources, their backing state, and adapters must outlive
their allocations and all containers using them. Concurrent destruction is not
safe. The base destructor does not reclaim outstanding allocations.

`system_resource` uses the system allocation functions, ignores hints, and is
safe for concurrent calls. All instances compare equal. It may block or allocate
internally. `default_resource()` returns a process-lifetime system resource.

`allocator<T>` is a non-owning standard allocator. Its default constructor
uses `default_resource`; its resource constructor and converting constructor
preserve the supplied resource. `resource()` returns that resource. Equality
uses resource equivalence; copy assignment does not propagate, while move
assignment and swap do. Allocation checks multiplication overflow and throws
`std::bad_alloc` on overflow or failure; deallocation does not throw.

`retained_allocator<T>` is a standard allocator that owns a shared handle to
its resource. Its default constructor and a null handle use `default_resource`;
`handle()` returns the supplied handle and `resource()` returns the effective
resource. Copies and rebinds retain the handle, including in an
`allocate_shared` control block until its final deallocation. The resource must
itself own or otherwise outlive its backing state. Equality, propagation,
overflow, exceptions, blocking and thread safety follow `allocator<T>` and the
underlying resource. Separate allocator instances can be copied concurrently;
concurrent mutation of the same allocator object requires synchronization.

`pmr_resource` is a non-owning `std::pmr::memory_resource` adapter constructed
from a resource; `resource()` returns it. Adapters compare equal exactly when
their underlying resources do. Allocation and deallocation forward to the
resource. Adapter operations have the same thread-safety and blocking behavior
as the resource. Throwing entry points require exception-enabled callers;
headers and `try_allocate` remain usable with exceptions disabled. The existing
memory feature manifest's exception-free capability describes the original
caller-backed APIs and does not imply that these throwing entry points can be
used safely without exception handling. ABI stability is not promised.

## Scheduler resource

`scheduler_resource` is an opt-in, shared resource. Its constructor and
`make_scheduler_resource` accept a slab reservation size in bytes (default
1 MiB); metadata setup can throw `std::bad_alloc`. Zero-size requests use
the system allocation path. On Linux it reserves a
bounded window for small allocations. `fixed_available()` reports whether
the window and heap were established; individual requests can still fall
back to the system allocator when the window is exhausted or unsuitable.
Other platforms use the system allocator. Hints are ignored. Allocations
and deallocations are thread-safe, may block on a mutex, and slab refill may
enter the kernel. `try_allocate` returns null on allocation failure, while
`allocate` throws `std::bad_alloc`. Equality is object identity. A resource
must outlive all its allocations; `retained_allocator` and a shared factory
handle allow standard allocator-backed state to retain it. Deallocation must
use the original size and alignment and occur exactly once. No ABI stability
is promised.

The `scheduler_resource_options` overload can opt into a bounded extent arena
with `extent_bytes`, rounded down to a 2 MiB multiple. On Linux, allocations
above 4 KiB try the arena before system fallback; unavailable reservations and
other platforms use system fallback. The original size-only overload does not
reserve an extent. The resource and retained allocators must outlive allocations.

Constructing `scheduler_resource(options, budget_domain, slot)` opts its
slab cache into a shared fixed budget. The resource exclusively claims
that slot through destruction. Construction throws `std::invalid_argument`
if the slot is missing or occupied, and may throw `std::bad_alloc` for
metadata. Budget exhaustion uses the ordinary system fallback. Extent
allocations and extent pressure relief have their existing behavior.

See [Cache budgets](../memory/cache-budget.md) for sizing and
ownership rules.

`relieve_pressure(page_budget)` inspects at most that many extent pages and
returns inspected and successfully advised page counts, plus supported,
deferred, and failed flags. It uses a nonwaiting lock attempt, does not allocate,
and may enter the kernel. It only advises free pages; live allocations remain
valid. A zero budget performs no inspection. Calls are thread-safe but must not
be made while holding a scheduler queue or core-permit lock. Construction may
throw `std::bad_alloc`; pressure reporting is `noexcept`.

`allocation_origin` names `null`, `slab`, `extent`, and `system`.
`origin(pointer)` returns the route used for a live allocation obtained from
that same resource, or `null` for a null pointer. Invalid, stale, interior,
and foreign pointers are outside its contract; it does not validate ownership
or liveness. The caller must prevent deallocation while querying the pointer
and keep the resource alive. Concurrent queries and other resource operations
are safe under that condition. The query reads immutable reservation ranges,
does not allocate or block, and is `noexcept`. On platforms without fixed
reservations every live allocation has `system` origin.
