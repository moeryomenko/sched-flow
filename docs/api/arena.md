# Arena preparation and reclamation

Include `<sched-flow/memory.hpp>` and link `sched_flow::memory` from
`find_package(sched-flow CONFIG REQUIRED COMPONENTS memory)`. The types are
in `sched_flow::memory`. This implements the checked setup and storage
lifetime boundary of specification §§13.4, 20 and 31.4. The installed
manifest identifies these facilities under `partial_modules.MEMORY`.

## Storage, sizing and preparation

An `arena` is stable, caller-owned metadata for one reusable unit.
Construct it with a configured `root_account` and use multiple records
for independently reusable units. The root tracks promised and retained
bytes. A `reclamation_domain` separately accounts for the complete
prepared backing of every attached arena, including idle and closing
arenas. Neither account measures residency, registration, pinning or RSS.

The requirements for the `arena` and `reclamation_domain` records are
their installed `sizeof` and `alignof`. Neither record is movable. Keep
the records, root, borrowed bytes and any backend context alive through
reclamation. `arena::requirements(descriptor, backend)` acquires nothing.
It returns `arena_layout {bytes, alignment}` for the backing. The
`arena_descriptor` supplies a positive exposed size, a power-of-two
alignment, and optional huge-page, population and locking policies. Extent
is rounded to the largest of the alignment, root quantum and backend
granularity. A native backend guarantees its advertised granularity as
base alignment; a larger requested alignment is unsupported. Caller
backing uses exactly the required prefix of a sufficiently large span.
The unused suffix is outside this arena and its budget.

`domain.start(reclamation_config)` takes an allocated byte cap, a positive
maximum number of attached arenas and a `reclamation_policy`. The default
`external_maintenance` creates no thread. Explicit `independent_service`
creates one native maintenance agent on Linux (`service_supported()`).
It polls at the configured interval (1–1,000 ms); startup does not fall
back to another policy. The agent's native resources are separate from
caller metadata, arena backing and execution agents.

Call `domain.prepare(arena, descriptor, backing_or_backend[, signal])`
on the setup/maintenance path. For borrowed bytes, supply exclusive
writable storage. The domain validates extent, alignment, byte and record
capacity and overlap with known metadata and bindings. The caller must
exclude overlap with unrelated live objects, standalone slots, and
bindings in other domains.

An `arena_backend` explicitly authorizes mappings. Its nonthrowing `map`
transfers exactly the requested extent at the advertised alignment on
success, or unwinds its own acquisitions on failure. Optional `prepare`
applies policy steps. Its infallible `release` must undo all effects,
including partial policy effects. The hooks run only on setup/maintenance
paths, must not reenter the domain and must not depend on execution agents.

`native_arena_backend()` supplies Linux anonymous read/write mappings. It
can request or discourage transparent huge pages, populate readable or
writable pages with `MADV_POPULATE_READ` or `MADV_POPULATE_WRITE`, and
request `mlock`. The borrowed-backing overload does not request these
native operations. Native release unmaps the entire mapping and ends its
locks; failure of this infallible release contract terminates. The
library cannot report successful retirement with unaccounted mapped bytes.

An unbound arena is `reserved`. In `preparing`, it acquires backing and
applies requested steps in huge-page, population and locking order.
On strict failure, any acquired mapping is released before returning and
the arena is `failed`; no ready generation or charge survives. Layout and
budget checks can reject the request before changing state. On best-effort
failure, the arena can still become `ready` with individual step outcomes.
`arena_preparation` contains the new generation, layout and an
`arena_step_result` per policy. `arena_step_status` distinguishes
`not_requested`, `applied`, `unsupported` and `failed`; a native diagnostic
is included when available. `applied` reports success at setup time. For
huge pages it reports that the hint was accepted; actual huge-page
backing and later fault behavior require separate observations.

`arena_issue` contains an `arena_stage`, a `memory_error` cause and an
optional native diagnostic (zero when absent). `layout` covers invalid
configuration, extent, overlap, alignment, capacity and generation;
`mapping`, `huge_pages`, `population` and `locking` identify setup steps;
`service` identifies configuration/start/join errors or a domain that
still has attached arenas. Preparation is synchronous setup. A runtime
coordinator keeps its work gate closed until all independent setup steps
succeed. If a later startup step fails, the coordinator closes and
reclaims earlier successful bindings before discarding their backing.

## Admission, detachment and reclamation

`arena.try_reserve(generation, mode)` accepts only a prepared and open
generation. The root ledger reserves the rounded capacity and returns an
ordinary `reservation`. Materialization, abandonment, slicing and
imports use the same accounting as [root retention and leases](memory-account.md).
Failure leaves no charge. `arena_closed` rejects a sealed or unavailable
arena; `stale_generation` rejects a mismatched generation on an open
record. `busy_unit`, `capacity_exhausted` and `contention` retain their
ledger meanings; `contention` also applies to a competing arena
publication attempt. This primitive reserves one arena unit. It neither
prepares backing at admission nor substitutes for atomic reservation of
a full runtime frontier.

The optional `arena_return_signal` is an internal, bounded, nonthrowing
online wake hint after the unit becomes idle. Its `notify` can run
concurrently on releasing threads. It must not block, run user work
inline or acquire maintenance ownership. It cannot access the returned
bytes or assume that the unit will still be idle.

During teardown, the external coordinator calls `arena.detach_returns()`.
It seals admission and online returns and moves a ready arena to
`closing`. If it returns false, a publisher is still retiring; retry
outside protected execution until it reports true. Only then may the
execution notifier be destroyed. Already accepted promises can still
materialize or abandon, and leases can still be sliced, imported or
returned. Final release performs bounded ledger/atomic updates and, only
online, the internal wake. It never allocates, waits for maintenance or
unmaps. Keep a lease for each outstanding native access or reuse
obligation.

In `external_maintenance`, `domain.reclaim()` scans the bounded attached
set on a maintenance thread and returns the number of closing arenas
reclaimed. `independent_service` delegates that scan to the service
(`reclaim()` returns zero in this mode). Neither scan waits for a lease:
a busy arena stays attached for a later scan. An arena is `released` after
mapping release, unlink and budget settlement. Its record and backing can
then be reused. `domain.used()` reads the allocated-backing charge under
the maintenance gate. `domain.finish()` fails with `busy_unit` while any
arena is attached; otherwise it stops and joins the independent agent if
configured. Execution join has no effect on this domain's lifetime.

Admission, retirement, phase observation and detachment can run
concurrently. Serialize setup and detachment for each record, serialize
`start` and `finish` calls, and exclude all other calls during an object's
destruction. Domain operations may block on maintenance serialization;
`finish` may also block on native join and must run on an external
coordinator. Arena destruction requires `reserved`, `failed` or
`released` state. Domain destruction requires a successfully finished or
unused domain and does not implicitly join. These interfaces do not throw.
There is no stable binary-layout promise across builds.
