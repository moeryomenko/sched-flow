# Caller-backed managed flow frontiers

Include `<sched-flow/flow.hpp>` and link `sched_flow::flow` from
`find_package(sched-flow CONFIG REQUIRED COMPONENTS flow)`. The namespace is
`sched_flow::flow`. The installed manifest lists a partial `FLOW` module.
The [optional Clang analyzer](../compiler.md) can generate the same
description types from a checked recipe.

## Plan and storage

`description` contains a finite DAG. Each `node_id` is an index in `nodes`.
Each `node` declares a `route` (CPU, I/O or control `domain`, execution
class ID and resource target ID), `stage_kind` (`useful` or `cleanup`) and a
list of accesses. `root_gate` checks every route against its immutable
allowlist. IDs and route values are labels; they do not confer permission.

An `access` names a resource index, byte offset, nonzero length and memory
access mode. Resource indices address `bindings` first, then `future`.
Each live `binding` supplies a `memory::lease` and the expected owner plus
generation. The lease must come from the gate's configured root account;
an imported lease must first be explicitly adopted into that account.
Accesses are relative to the lease's authorized span (including slices),
not the reuse unit's total charge. The gate retains copies of the live
leases without reacquiring unique storage. Each future resource is a memory
ledger reservation; offsets are relative to the request's exposed bytes,
and the ledger charges the full reusable capacity. The first stage to
access a future resource materializes it and obtains its real identity.

`access::ownership` defaults to `lease_ownership::borrow`. An access marked
`lease_ownership::transfer` must name a live binding whose `transfer_source`
points to the same mutable lease object as `lease`. A transfer source may
appear in only one binding, and that binding must have at least one transfer
access. Several stages can refer to the same binding. On successful
admission the gate moves that lease into its backing, emptying the source.
It releases the moved lease on retirement. The transfer moves one ownership
hold for the bound lease, even for an access to only a subrange, and does not
revoke other lease objects or authorize a stage pointer to escape. On
failure the source lease remains unchanged. Keep exclusive access to each
transfer source object through the entire `try_accept` call.

An `edge` is a semantic prerequisite. `require_success` skips a successor
if a predecessor fails or stops. `after_terminal` orders access without
requiring success; use it for mandatory cleanup and explicit failure
handling. An `after_terminal` edge does not imply the predecessor produced
valid data. The gate rejects cycles, duplicate edges and overlapping
accesses from unordered nodes if either access writes. Transitive
dependencies count. Read/read and disjoint accesses can proceed in
parallel. Distinct resource indices or import slots do not excuse overlap:
the gate compares the authorized byte intervals, even when local
identities differ. Address overlap does not establish a shared identity or
discount the ledger charge.

Use one gate for a managed access domain. While a flow is accepted, the
gate reserves its declared ranges against conflicting accesses from other
flows on that gate, until retirement. The caller must coordinate unmanaged
and external accesses, including native aliases, separate gates and
multiple mappings of the same memory that do not share virtual byte
intervals. As with the memory ledger, give independently reserved reuse
units exclusive backing. The gate does not infer a process-wide lock from
a lease or mediate access outside its declared stages.

`frontier_limits` bounds the active flow count and the node, edge, access
and resource counts per flow. Construct a `flow_slot` for a single
`root_gate`, with disjoint typed `storage`: one `node_slot` per node,
one `access_slot` per access, one `edge` per edge, one `memory::lease` per
live or future resource, and one `memory::reservation` per future resource.
Lease and reservation records must be empty before use. `try_accept` also
requires transient scratch of `nodes.size() * nodes.size()` bytes for
reachability; the multiplication is checked before use. Each typed record
uses the `sizeof` and alignment of its public type. Scratch, descriptors
and typed backing must not overlap each other, live payloads or future
payload backing. Each concurrent admission needs its own scratch.

The caller supplies stable storage for the account, allowlist, gate, flow
slot, typed records and reuse units. Keep the descriptions and input lease
objects unmodified by the caller through `try_accept`. On success the gate
owns the copied or moved lease and reservation obligations and borrows the
typed records until `try_retire` succeeds. Do not modify or recycle those records during
that time. Keep units, payload backing and their account alive until final
lease retirement, including exported leases. The gate and slot also stay
alive through any calls using their observed identities. Destruction of an
accepted slot or a gate with accepted flows calls `std::terminate`;
neither destructor waits or implicitly cancels.

## Admission, drain and retirement

1. `try_accept(slot, description, scratch)` checks bounds, route
   authorization, graph and ranges. It takes the complete batch of future
   promises from the ledger, then installs the copied metadata and live
   leases with no remaining fallible work. Failure adds no accepted flow,
   grants no rights, and leaves charges, transfer sources and
   lease/reservation storage unchanged. Scratch and private access records
   can be overwritten.
2. The returned `flow_handle` is a copyable, non-owning identity. Its
   generation detects reuse of accepted state in the same live storage;
   it does not extend the lifetime of the gate or slot. A default, retired
   or wrong-gate identity does not authorize dispatch.
3. `seal_roots()` permanently closes external admission. An acceptance
   already past the gate check can publish or fail normally. Accepted
   flows retain their fixed routes and one start per planned node; there
   is no graph mutation or new right beyond those nodes. A descendant
   never reopens a public scope.
4. `try_start(handle, id)` returns a unique, movable `stage` once all
   incoming prerequisites are terminal and allow it. It reports `skipped`
   and publishes stopped if prerequisites require success and failed, or
   if the useful stage was cancelled. Call it for pending nodes even
   after cancellation so skip propagation can reach cleanup.
   `try_cancel(handle)` prevents new useful advancement and sets the
   cooperative `stage::stop_requested()` flag for running stages. It does
   not force a running stage to finish or prevent eligible cleanup.
5. On an engaged `stage`, `target()` identifies its authorized route;
   `bytes(index)`, `writable_bytes(index)` and `identity(index)` access a
   declared range and its actual lease identity. The index is local to the
   node. A returned span only borrows data; all CPU, external and native
   accesses through it must finish before the stage does. `finish(outcome)`
   consumes the right and publishes all preceding writes; successors
   acquire that publication. `finish`, destruction of a moved-from or
   finished stage, and repeated `finish` have no effect on a spent right.
   Destruction or move assignment over a live right publishes `stopped`.
6. `try_retire(handle, outputs)` requires every node to be terminal.
   Without outputs it releases all holdings; otherwise pass one empty
   lease per future request. It transfers each materialized future lease
   to its corresponding output, including storage written by a stage
   that failed. The caller must use the operation outcome to determine
   data validity. Never-materialized entries remain empty and their
   promises are abandoned. Retirement ends the gate's access reservation;
   consumers of exported leases coordinate their later accesses.

Methods are `noexcept` and do not allocate, wait for capacity or run stage
or application work. Gate mutation methods make one nonblocking
transaction attempt and can return `contended`; `seal_roots`,
`stage::finish` and stage release do not need that gate.

When `try_retire` releases the last lease reference to an arena unit or
abandons a reservation for one, it can invoke the configured
`arena_return_signal` synchronously while the gate transaction is still
held. The wake hint runs after the unit is marked idle and only if online
returns were open when the return began. Keep the notifier context alive
until `arena.detach_returns()` reports true. The hint must be bounded and
must not block, run user work inline or acquire maintenance ownership.
See [arena return notifications](arena.md#admission-detachment-and-reclamation).

- `try_accept` validates live leases in a linear pass over the bindings and
  searches the route allowlist linearly for each node. It checks one
  backing lease slot per live or future resource. Each transfer binding
  adds a scan of the live bindings and a search of the new flow's access
  records. Reachability scans the edges and takes at most cubic work in
  the node count. For each new access, the gate checks earlier accesses
  in the same flow and scans the access records of each active flow.
  The ledger also checks future reservation requests pairwise within the
  batch, if any.
- `try_start` scans the accepted edge span and the node's accesses.
- `try_retire` scans the bounded active-flow list, the retiring flow's
  node, lease and reservation records, and any supplied output leases.
- `try_cancel`, `seal_roots`, `stage::finish` and stage release do not scan
  those records.

These are configured work bounds, not wall-clock or signal-safety
guarantees. Gate methods can run concurrently with separate inputs and
output objects. Publish handle or stage transfers with ordinary
release/acquire synchronization, and synchronize use of the same `stage`
object against moves, `finish` or destruction.

| `flow_error` | Meaning |
|---|---|
| `roots_sealed`, `contended` | External admission is closed, or an immediate gate/ledger transaction could not enter. |
| `invalid_flow`, `invalid_description` | An invalid accepted identity, empty graph, or invalid/duplicate graph declaration. |
| `unauthorized_route`, `invalid_binding` | A route outside the allowlist, an unknown resource, a lease from the wrong root or generation, or an invalid transfer source. |
| `invalid_range`, `access_denied` | An out-of-bounds or empty range, an invalid access index or mode, or insufficient write rights. |
| `cyclic_dependency`, `conflicting_access` | A cycle or an unordered overlapping read/write or write/write access. |
| `frontier_exhausted`, `capacity_exhausted` | A configured graph/active-flow bound or descendant ID was exceeded, or the ledger cannot reserve the complete batch. |
| `overflow`, `invalid_storage` | Unrepresentable sizing/identity, or invalid or insufficient caller backing. |
| `not_ready`, `already_started`, `skipped` | A prerequisite is pending, the stage right was used, or cancellation/dependency failure published a stopped stage. |

## Runtime integration boundary

This component owns graph validation, storage reservations and one-shot
eligibility, as defined in §§13–14. An integrated runtime must keep the
gate and dispatch identities under its own authority. It must reserve
queue/handoff, native identity, scope/stop association, terminal delivery
and independent cleanup records before acceptance becomes visible, and
return all tentative runtime-owned records if `try_accept` fails. These
records are separate from typed FLOW storage; no native or scheduler
resources are acquired here. In particular, keep the same accepted class
authorization when transferring a right to a provider. Acquire the
complete legal set of active permits at execution eligibility, without
waiting across domains holding a partial set. Persistent storage can
cross those handoffs.

The provider retains a `stage` through its final conflicting access,
including native retirement. Obtain and hold any SAFE `work_ref` needed
to protect the operation/control state across the publication and retirement
tails. A data-ready stage status does not retire operation references,
and it does not itself wake an executor: the provider must supply bounded
pending notifications, retirement retry ownership and final delivery
outside scheduler locks. A provider with live native access cannot drop
its stage as a cancellation shortcut. Preserve accepted lanes and
cleanup paths through drain or cooperative cancel; execution quiescence
also covers the remaining SAFE/control and callback obligations.

The component does not offer a runtime, provider, public scope, sender,
quiescence observer or `join`. A caller cannot use this DAG to model or
prove dependencies hidden in arbitrary callbacks; an integration must
separately prohibit a flow waiting for a scope/runtime quiescence that
includes that flow.

The [managed runtime](runtime.md) accepts this same description with a
per-node execution binding for its CPU, control and buffered FILE routes.
It supplies provider reservation, execution, terminal results and
shutdown integration.
