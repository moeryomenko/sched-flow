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

`pmr_resource` is a non-owning `std::pmr::memory_resource` adapter constructed
from a resource; `resource()` returns it. Adapters compare equal exactly when
their underlying resources do. Allocation and deallocation forward to the
resource. Adapter operations have the same thread-safety and blocking behavior
as the resource. Throwing entry points require exception-enabled callers;
headers and `try_allocate` remain usable with exceptions disabled. The existing
memory feature manifest's exception-free capability describes the original
caller-backed APIs and does not imply that these throwing entry points can be
used safely without exception handling. ABI stability is not promised.
