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
