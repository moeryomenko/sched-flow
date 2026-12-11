# Cache budget domain

`cache_budget_domain` computes immutable byte grants for an ordered set of
slots. Each slot specifies initial, minimum and maximum capacity; initial and
minimum must not exceed maximum. Construction throws `std::invalid_argument`
for invalid inputs and may throw allocation exceptions. Empty slots and a
zero budget are valid. Minimum grants are reserved in order, then remaining
budget is distributed in order up to each initial capacity. If minima exceed
the budget, later slots receive only the remainder. The sum of grants cannot
exceed the budget, even for maximum-sized inputs.

Participating resources claim one slot exclusively. The domain can be
destroyed before a resource: the claim retains its state until the resource
releases it after its cache is destroyed. Concurrent claims are serialized.
The domain does not resize caches, detect pressure, or enforce limits itself;
the resource must enforce its grant. Unparticipating resources are outside the
budget. Grants cover reusable cache capacity, not live objects, metadata,
fragmentation, or retained extents. ABI stability is not promised.

Pass the same domain and distinct slot indices to `worker_resource` and
`scheduler_resource` to enforce one budget across their slab caches. A
refill must fit the entire slab size in the grant before it exposes any
reusable slots. This conservatively bounds reusable capacity even if every
live object in an admitted slab is later freed. A grant smaller than the
required slab size may therefore leave budget unused. Inactive slots do not
lend their grant. There is no separate transfer cache in this implementation.

Grants remain fixed through pressure events and worker retirement. The
scheduler's existing extent pressure handling applies only to extents.
The opting-in resource's claim is released after its backing is destroyed.
The configured budget does not cap total virtual address space or RSS.
Adaptive resizing and comparisons are separate from fixed budget admission.

On the Linux shared fixed resource, an allocation that encounters the
resource gate held can switch the slab fast paths to size-class gates
once it owns the resource gate. The switch is one-way. Refill takes the
resource gate before the class gate and charges the same byte grant
across all classes. Cached allocations and returns need only the class
gate after the switch. Release a class gate before requesting a refill.
A live allocation identifies a published fixed slab whose class and
directory entry stay stable through the return, regardless of which
thread frees it. Adaptive maintenance continues to own the shared heap
under its resource gate.

## Adaptive credit reconciliation

The private adaptive ledger tracks each owner's committed grant, cached
charges and one in-flight reservation. An unpublished reservation consumes
grant headroom. Publication and cancellation each settle its ticket once.
A budget cut below committed credit freezes growth and admissions, and
invalidates publication of outstanding reservations. Reservations stay
charged until their owner settles them.

A shrink keeps the old grant committed until the matching acknowledgement.
The owner must make enough cached blocks unavailable, report the corresponding
released bytes, and settle any reservation before acknowledging. A superseded
or duplicate acknowledgement releases no credit. Detachment requires a zero
grant with all tickets settled. Attaching again assigns a new owner generation.

Transfer reserves space in the destination grant and moves the cached charge
from the source in one serialized transaction. If the destination cannot
accept the charge, the source retains it until the caller chooses how to
dispose of the block. The reference ledger is caller-serialized. An exclusive
owner may consume a cached block locally and report the released charge before
its next refill or shrink acknowledgement. Delayed reporting conservatively
reduces available headroom.

The worker and shared slab heaps use the same adaptive admission path.
Backing-only slots are outside the reusable cache and can supply one live
allocation on a slow-path miss, including at a zero grant. Only
usable-size-charged blocks appear on reusable free lists. Each local cache
hit journals its consumed credit using owner-local state. The same owner
can recycle the still-charged bytes without a ledger operation until a
budget cut or shrink closes that route. Shrink acknowledgements come from
the owner after the relevant reusable entries are removed.

Remote producers publish intrusive, uncredited returns while holding the
directory guard and slab mutex. The heap reports pending bytes and the age
of the current nonempty backlog. The collector releases the slab mutex
before any ledger operation. At zero headroom the collector moves the
return to a withheld list. Withheld bytes remain visible in backlog
diagnostics until credit is obtained or backing retirement removes them.
They cannot supply an uncached allocation.
For adaptive heaps, bounded maintenance can retire an empty slab range
after the directory grants exclusive removal. This makes its address range
eligible for reuse; changing permissions does not imply physical purge.
