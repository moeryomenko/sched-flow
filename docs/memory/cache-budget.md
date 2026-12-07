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
