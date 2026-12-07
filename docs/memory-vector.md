# Vector buffers

`vector_resource` is a non-owning view of a prepared `arena` and its
generation. Keep the arena, reclamation domain, root account and resource
alive for all calls; returned leases must be released before arena
reclamation. Acquire with the minimum byte count and a power-of-two
alignment, such as 32 for AVX2 or 64 for AVX-512 when required. An
insufficient arena, zero bytes or invalid alignment returns
`invalid_request`. Other admission errors propagate from the arena. The
returned writable lease spans the entire arena. Copies and slices retain the
buffer and prevent reuse until all are released. Concurrent acquisition
follows the arena admission contract and may return contention or busy.

Prepare the arena on a setup or maintenance path, including any population
and optional transparent hugepage preference. `arena_preparation` reports
whether each optional step succeeded; use non-strict preparation for ordinary
page fallback. The vector resource neither prepares nor zeroes pages and
does not assume residency or hugepage backing. Acquire performs no allocation
or blocking preparation and throws no exceptions. It does not promise a
performance improvement.

This API returns typed arena leases rather than implementing the polymorphic
`memory_resource` byte-pointer interface. M10 VES buffers can retain and
slice those leases so the arena remains unavailable until all consumers
finish. The deterministic vector test requests hugepage preference on caller
backing and checks the unsupported-advice fallback before acquiring a lease.
