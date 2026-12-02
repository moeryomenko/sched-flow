# Root retention and reuse-unit leases

Include `<sched-flow/memory.hpp>` and link `sched_flow::memory` from
`find_package(sched-flow CONFIG REQUIRED COMPONENTS memory)`. The API is in
`sched_flow::memory`. It implements the root retention and lease primitives
from the design specification §§13 and 36.1. The installed manifest lists
these facilities under `partial_modules.MEMORY`. The library and its account
operations are usable in an exceptions-disabled consumer with caller
backing. The package does not advertise complete MEMORY or STATIC profiles.

## Root and caller storage

`root_account`, `unit_slot`, and `reservation` are typed caller storage.
Requirements for individual records are their `sizeof` and `alignof` from
the installed headers. An admission of `n` units requires `n` distinct
slots, `n` request descriptors, `n` default-empty output reservations, and
one backing span per unit. The caller owns all of these resources. A slot is
bound to a root by construction. The root and each slot stay at a fixed
address. Keep the root, slots and backing alive until all their reservations
and access/reuse obligations end. A request descriptor need only live
through `try_reserve`.

Use [arena preparation and reclamation](arena.md) when a reuse unit needs
checked setup, an allocated-capacity charge or detachment from execution
before its last reservation or lease is returned.

Call `root_account::configure(cap, quantum, max_batch)` once, with exclusive
access before sharing the account. The cap and quantum are byte counts.
`quantum` is a nonzero power of two, `max_batch` is positive, and `cap` is a
multiple of `quantum`. A zero cap prohibits positive charges. Cap settings
up to `UINT32_MAX` quanta are supported, subject to the `size_t` byte range.
This representation allows a single lock-free atomic update of both
counters; select a coarser accounting quantum for larger arenas. The
component requires lock-free 64-bit, word-sized and boolean atomics.

`rounded_capacity(capacity_request)` is a sizing query. It rounds
up to a multiple of the larger of `alignment` and `quantum`, both of which
must be nonzero powers of two. It acquires nothing. For reserve requests,
the backing address must satisfy the requested alignment and its extent
must be at least that rounded minimum and a multiple of the root quantum.
The entire backing extent is charged, including allocator size-class
rounding and any padding outside the exposed range. Zero payload requests
are rejected.

The caller supplies exclusive backing per independent reuse unit. Pass
the actual reusable extent, even for caller-borrowed bytes; an address or
an overlapping view alone does not establish a common unit identity.
Within a batch the library checks for repeated slots and overlap among
payload regions and the supplied metadata. Across calls and roots the
caller is responsible for exclusive backing, unless sharing through
existing leases or explicit import. The library does not own, access,
allocate, or unmap caller payload storage.

## Admission and settlement

`try_reserve(requests, output)` takes equally sized nonempty spans within
the configured `max_batch`. On success each empty output receives a
move-only `reservation`; on failure all output entries, identities and
charges are unchanged. Admission is atomic for the whole batch. Work is
bounded by the configured size; overlap validation compares pairs of
requests. There is no allocation or wait for capacity.

`reservation::materialize()` consumes the promise, creating a `lease` and
atomically moving its charge from reserved (`R`) to retained (`U`). Backing
was checked at admission, so materialization does not contend for capacity
or perform another fallible preparation step. An empty reservation
materializes to an empty lease. `reset()` or destruction abandons an
unmaterialized promise, releases its charge, and retires its slot. Moving
a reservation leaves the source empty; move assignment first abandons any
promise already held by the destination.

`try_usage()` returns one coherent `retention_usage` snapshot in bytes:
`retained`, `reserved` and `cap`. The snapshot takes no admission lock and
returns `contention` if a cap change overlaps its bounded copy.
`try_set_cap()` cannot shrink the bound below `retained + reserved`; a failed
update leaves it unchanged. A cap change, admission or import may return
`contention` from an immediate attempt to enter the root's short transaction.
These operations neither spin nor queue deferred work. A caller that
retries owns the policy and any retry storage. Settlement, copying and
final release operate independently of the admission transaction.

Errors are `memory_error` values in `std::expected`:

| Error | Meaning |
|---|---|
| `invalid_configuration` | An unconfigured root, repeated configuration, or invalid cap, quantum or batch configuration. |
| `invalid_request` | An invalid count, output, local slot binding, alignment, access mode, extent multiple or zero payload. |
| `overflow` | Unrepresentable rounding, cap or batch charge, or exhausted slot generation. |
| `short_backing`, `misaligned_backing`, `overlapping_backing` | The supplied backing does not satisfy the layout; a repeated unit in a batch also reports overlap. |
| `capacity_exhausted` | The complete batch/import does not fit, or a proposed cap is below outstanding charges. |
| `busy_unit` | The selected slot still holds a promise or retained unit. |
| `contention` | A concurrent transaction held the admission gate, or a cap change overlapped `try_usage()`. |
| `invalid_range`, `access_denied` | An invalid slice or an access mode that the current lease does not authorize. |
| `unsupported_import` | The input lease is empty, belongs to the destination root, or was itself imported. |

## Lease identity, transfer and reclamation

A live `lease` reports `identity()` (`unit_identity`), `root()`, reuse-unit
`capacity()` and base `alignment()`, and its range's `mode()`. Only a
materialized, prepared unit produces a lease. An identity is the slot's
address plus its nonrepeating generation over that slot object's lifetime.
Identity is observational, provides no ownership, and must not be used to
compare lifetimes across destruction and reconstruction of a slot. A
default-constructed, reset or moved-from lease is empty; it has no root or
identity, zero capacity and alignment, and an empty read-only range.

`bytes()` returns a read-only span for the authorized range.
`writable_bytes()` returns that range as a mutable span only for a
`read_write` lease. `slice(offset, length, mode)` creates another lease
within that range, with equal or weaker access. Empty subranges are valid
and continue to keep the unit alive. To split, take disjoint slices and
release or move the original handle as appropriate. Subranges are not
necessarily aligned to the unit's base alignment. Spans borrow the bytes:
keep a corresponding lease alive for the entire access. Access modes bound
what a handle can expose; they do not coordinate simultaneous writes.

`buffer_lease` is an alias for `lease`. `const_buffer_lease` retains a
read-only slice of a live lease. Its static `slice(source, offset, length)`
and member `slice(offset, length)` use the same checked bounds as `lease`.
They return `memory_error::invalid_range` on an empty source or an invalid
range. `operator bool()` indicates whether it holds a lease, `identity()`
reports the actual unit identity, and `bytes()` borrows the read-only
range. Default construction and moving from a handle leave an empty
value; copying preserves its reference. It exposes no writable span and
does not freeze the backing against other handles.

Copying, slicing, and moving within the same root do not acquire a second
charge. Copying is nonthrowing and retains the unit; moving leaves the
source empty. As with other lifetime owners, assignment settles the
previous destination. Hold or transfer a lease for each independent
application, kernel-access or reuse obligation, including a buffer offered
for kernel receive. A distinct device or CPU permit may be released earlier.

`try_import(destination, source)` requires an idle local slot and a live
first-party lease from a different root. It preserves the source range and
access mode and keeps a copy of the source lease inside the destination
slot. The local identity is distinct, and the destination conservatively
charges the entire source unit rounded to the destination quantum. The source
account remains charged until its own last obligation ends. Repeated
imports charge each destination unit independently; imports of imports
are rejected so last release stays bounded.

`lease::reset()` and destruction release one reference. Final release
performs bounded reference/account updates and marks the slot idle. For
standalone slots the caller is the reclamation owner:
`unit_slot::idle()` acquires the retirement
publication, but does not claim the slot. Before repurposing or reclaiming
backing, exclude new admission for it and observe its retirement. No user
work, native release or arena maintenance runs inside this path. An open
arena can issue its configured bounded online wake hint.
Retention does not measure allocated, mapped, prepared, registered or
resident capacity. A returned idle unit may still occupy allocated or
registered storage. Active permits, mapping budgets, runtime-wide
admission of other resources, and maintenance placement are separate.

After configuration, callers may use account operations concurrently with
distinct output objects and may pass handles across threads with normal
publication synchronization. Multiple distinct leases for one unit can be
copied or released concurrently. Synchronize modification, destruction or
transfer of a handle or caller buffer against other access to that same
object. There is no stable cross-toolchain binary-layout promise.
