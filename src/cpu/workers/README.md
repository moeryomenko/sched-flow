# CPU worker fabric

The private fabric accepts caller-backed typed slots, core counters, and lane
bindings. It does not create threads or allocate work storage. A caller-driven
provider gives each lane to one driver, uses one monotonic nanosecond time
domain, and drives again when a dependency becomes ready, a permit is released,
control changes, or the chosen wake time arrives. Never mix the injected
`drive()` clock with the steady-clock `run()` loop. `run()` can be called by
an explicitly owned agent and uses the fabric's versioned parking predicate.
The installed hosted pool allocates these records at setup and explicitly
owns its configured `std::thread`s. Its one logical core group limits only
aggregate concurrency; it makes no claim to know the threads' physical cores.

The provider validates class authorization, pins lifecycle resources before
publication, and supplies lane-to-core bindings and the permitted vector
placement domain. CPU topology discovery, native affinity, kernel capability
validation and storage-account integration for managed-flow stages are
separate integration work.

Publication attempts the queue gate once and either reserves a slot or rejects
the operation. The bounded slot array divides into interleaved owner queues.
Remote publication rotates across compatible owners, using other free slots
when their queues are full. Each drive has a bounded rotating scan of the
shared index; a worker can take compatible work from another owner. A local
queue wins only a tie between unaged requests. It considers
control first, then deadline/priority within eligible classes with positive
weighted quotas. Age or a bounded count of bypasses takes precedence over
priority. An aged request waiting for refill reserves its class's conflicting
dimensions; unrelated classes and dimensions may continue. An aged request
with refill credit and compatible core capacity has first claim to the next
global permit. A core-saturated entry retries on settlement; dependency work
retries on `ready()`. Refill and deadline deferral use the earliest absolute
wake time. The queue gate serializes ledger probes, commits and settlements
from this fabric, so these attempts cannot contend on a separately owned ledger
gate. No receiver, payload or retirement transfer runs under either gate.

Each queue slot owns one SAFE publication/work reference through its ledger
segment. Dispatch commits the entire plan on the actual lane immediately
before invoking the finite work body; settlement returns permits without
refunding tokens. A stopped deferred entry does not run. An accepted owner may
supply a retirement hook with an already reserved slot on an independent
RET lane. The hook transfers the drain reference outside the gate and must
return promptly; completion waits for the acknowledgement. Rejection leaves
cleanup with the publisher. `stop()` and `ready()` are provider control calls
and may take the short queue gate; they are not a protected generic stop
callback thunk. The hosted schedule sender observes stop without registration.

The fabric freezes the segment's outcome before handing off callback
retirement. It moves the detached delivery action out of the slot via the SAFE
finalizer and releases the slot before calling a receiver. Successful data
delivery after asynchronous retirement uses a compatible lane. The pool's
close path never needs an ordinary slot: `finish()` rejects new work and
preserves accepted work until all slots and detached receivers retire. This is
conditional on finite active work, readiness/cancellation of deferred work,
and callback retirement progress. It does not preempt application code or
join any caller-owned agent.
