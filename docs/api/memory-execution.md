# Memory execution binding

`<sched-flow/memory/execution.hpp>` provides optional resource properties in
`sched_flow::memory`. `resource_environment` owns a shared resource handle and
answers both `get_memory_resource` and `get_allocator` with a retaining
allocator. A null handle selects the process-lifetime default system resource.
The resource must keep its own backing state alive; its synchronization rules
apply to all allocations. Copying a property retains the handle and does not
allocate. Concurrent mutation of one property requires external synchronization.

`schedule_with_resource(scheduler, resource)` calls the normal scheduling
operation and adds a resource property to the resulting sender's attributes.
It works with hosted and native task and vector schedulers. It does not allocate
scheduler operation states or change completion signatures, stop handling,
connection, or start; it forwards those operations to the original sender.
Scheduler and operation lifetimes retain their existing rules. The scheduler
call may throw as specified by the scheduler; copying the handle is nonthrowing.

For `ext::spawn` and `ext::spawn_future`, the allocation order is an explicit
resource overlay, the supplied environment's allocator, the bound sender's
allocator, then the existing system allocator. Pass
`with_memory_resource(environment, resource)` as the environment argument to
select an explicit resource. This overlay takes priority even when its handle
is null. The spawn allocation occurs before work is submitted, outside queue
locks; its standard allocator retains the handle through final deallocation.
Allocation may block and may throw `std::bad_alloc`; static `try_spawn` uses
caller storage and does not use this allocator. Existing senders, schedulers,
and spawn calls remain unchanged when this binding is not used.

`get_memory_resource` is an optional forwarding query. It returns the handle
reported by an environment; it does not select a fallback on its own. Query and
property operations do not block and do not throw. No ABI stability is promised.
