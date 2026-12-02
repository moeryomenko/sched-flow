# Managed Linux runtime

Include `<sched-flow/runtime.hpp>` and link `sched_flow::runtime`:

```cmake
find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)
target_link_libraries(app PRIVATE sched_flow::runtime)
```

The target is installed on Linux x86-64 with supported GCC or Clang GNU
drivers when `SCHED_FLOW_BUILD_URING=ON` and the exact liburing version is
configured. The runtime shares the FILE
provider's Linux 6.12 identity and capability checks. A configuration may
explicitly select `development_probe` with both kernel strings empty.
This keeps the native feature checks and omits the Linux 6.12 identity
check; a successful probe is development evidence only. There is no
blocking, scalar, unpinned, or alternate-provider fallback.

## Checked setup and ownership

`runtime_requirements(config)` validates the immutable agent and provider
choices and returns one execution region's byte size and base alignment,
plus the native plan (thread count, ring entries, and descriptor counts).
It also reports the separate control region's size and alignment and the
ordinary CPU, I/O and observer slot counts. It acquires nothing. Construct
a distinct `runtime_control` in typed caller storage. Pass the control
and writable execution span in the same `runtime_config`. Runtime sizing
is tied to the installed ABI.

`runtime_storage` names one configured `memory::root_account` and two
different ready `memory::arena` records prepared on that account by the
named `memory::reclamation_domain`. The application explicitly sizes and
prepares both arenas using the [arena API](arena.md). The domain controls
allocated capacity; the root account controls offered/retained capacity.
No new memory mappings, maintenance agents, or payloads are inferred
from the runtime binding. Bind the arenas exclusively for this runtime's
admission and return detachment. Keep the arena records, their payload
backing, account and domain alive through independent reclamation.

| Choice | Startup | Progress and join |
|---|---|---|
| `caller_driven` | Declare `authorized_threads = 0`. Bind all three lanes to the startup thread, whose affinity must already consist of exactly `cpu`. Startup initializes the ring on that thread and does not invoke external progress or create any thread. | The starter calls `drive(io, limit)`, `drive(cpu, limit)`, and `drive(retirement, limit)` regularly, including during shutdown. Drives are exclusive and may not reenter. `retired` permanently detaches the lane; stop driving it. `idle` means no eligible work in the sampled turn; call again because of external submissions, time, or native completions. A zero limit does no work. All lanes must stay eligible to progress. An external coordinator can wait concurrently; the starter may join only after all lanes retire. |
| `runtime_owned` | Declare `authorized_threads = 3` and an allowed CPU. The runtime starts exactly one pinned CPU worker, one independent callback-retirement agent, and one I/O owner. The retirement and I/O threads inherit the starter's affinity mask. No agent starts useful work before the startup gate opens. | The CPU agent parks via the fabric. The I/O owner uses the ring notifier and periodic steady-clock progress; the retirement agent polls its reserved lane. `drive` rejects external calls. External `join` joins those three handles only. |

`make_runtime(config) noexcept` validates mode, topology, provider, backing
extent/alignment/overlap, and prepared arena binding. It then binds typed
records in place and performs native setup. Use exclusive, nonoverlapping
caller regions; do not bind an execution span already in use through a
different control. The execution region remains live through join and
owner destruction. A control and its stable scheduler identity are
reusable only after `runtime_control::idle()` is true. That can occur after
the owner is gone: scheduler copies, kernel certificates, senders and
operation states can retain the independent control. Such handles do
not keep an execution agent alive and scheduler starts safely report
closure after runtime destruction.

`initialization_error` carries `cause`, `field`, and, for a failed system
call, its positive `native_status`. `provider_stage` is a diagnostic
index into the ring provider's setup stages, or `-1` when not applicable.
Bad configuration, short/misaligned/overlapping storage, an occupied
control, native failure, and unsupported capabilities are distinct.
The optional `checkpoint` is a nonthrowing setup-only diagnostic hook on
the calling thread. Returning a positive status fails setup at that step
and completes unwind; no handle is published and backing can be retried.
Started agents wait behind the startup gate during unwind. The I/O
agent that initialized the ring retires it, then only successfully
started owned agents are joined. Caller-driven unwind does not require
any future drive.

`runtime_owner` is unique and movable. Moved-from owners are empty.
Destroying a live owner before `join` is a contract violation and calls
`std::terminate`; it does not implicitly block, shut down, or join.
Serialize owner access with move, destruction, and external `join`.
Keep placement, cpusets, topology, and execution capabilities unchanged
through joining.

## Facilities and fixed limits

- `task_scheduler()` and `vector_scheduler()` name one CPU fabric and
  support ordinary `execution::schedule`. The latter also supports
  [registered CPU dispatch](cpu.md) using the pinned worker's detected
  capabilities. A raw vector schedule does not claim ISA execution.
  The fabric has one active CPU permit, eight ordinary queue slots and a
  ninth slot reserved to the managed handoff. Its ledger observes
  modeled segment traffic; there is no adaptive cross-domain policy.
- `io_scheduler(0)` schedules values on the ring owner. `schedule`,
  `schedule_at`, and `schedule_after` share eight ordinary slots. The
  relative forms use `steady_clock`, take nonpositive delays as immediate
  and report `invalid_deadline` for an unrepresentable delay or deadline.
  The shard has an eight-entry ring and one outstanding native transfer,
  at most 64 KiB per device request. Logical exact transfers can use
  multiple requests. There is an independent close record for each of
  two FILE descriptors and one callback and native deadline record.
  Unknown shards report `invalid_shard`; admission can report `busy` or
  `capacity`. Successful completion has owner affinity. A stopped
  receiver token is sampled at start and delivery; it does not wake
  a timer or cancel its deadline early.
- `when_quiescent()` has eight independent observer records. A full
  observer pool reports `capacity`, with no quiescence claim. Setup,
  connection, and destruction require no library heap allocation.
  The runtime exposes one managed buffered FILE flow at a time:
  no NET, STREAM, TRANSPORT, or advanced ring features are implied.
  Arbitrary sender DAGs may use ordinary scheduler operations;
  they do not acquire a managed descendant frontier or a FLOW
  reservation. The managed entry point below binds the concrete finite
  graph. General application-defined managed graphs are not exposed by
  this profile.

## Owned file → VES → file

On an external management caller, use `runtime_file::inspect(fd)` to
validate a required regular buffered positional file descriptor.
Inspection performs file metadata syscalls and does not consume ownership.
Inputs and outputs must be different descriptor numbers, with the
appropriate read/write access. `O_APPEND`, `O_DIRECT`, and other unsupported
file modes are rejected. Keep descriptors and status flags stable after
inspection. Do not retain aliases that can issue conflicting I/O; readback
from a separately owned descriptor is permitted after terminal completion.

Materialize a writable lease from each bound arena. Supply those leases
and the inspected descriptors to `transform_file(file_transform_request)`.
Both byte spans must be nonempty, 4-byte aligned, and equal in length,
with extent a multiple of `sizeof(float)`. They hold native binary32 data.
The operation accepts `never_stop_token` or `inplace_stop_token` from the
effective receiver environment. Connect and start the lazy sender once;
keep its operation alive through completion. Receiver capture,
destruction, and required queries must be nonthrowing. There is no hidden
allocator query or fallback.

`set_error(runtime_error)` means admission failed and **both descriptors
remain caller-owned**. Connecting consumes the sender's lease values;
on rejected start, their copies remain in the connected state until its
destruction. Successful admission transfers both descriptors and acquires
one scope association and the complete fixed frontier. Admission is
all-or-none: the two leases are already charged to the declared root;
the exclusive slot also owns native intake/retirement, vector handoff,
terminal delivery, and both close obligations. An application unable to
reserve its lease pair may retry after earlier retention retires.

The graph performs an exact owned read, dispatches the registered
split-mode AVX2 affine kernel with the declared scale/bias, writes the
entire result at the requested destination offset, and closes both
descriptors. Both I/O stages observe the optional absolute monotonic
deadline. Every use state retires before cleanup. There is no CPU active
permit held across I/O and no native device permit held across the
vector handoff. Once accepted, closing the public root gate cannot take
away the reserved handoff or cleanup rights. Value is delivered by the
I/O owner only after both descriptor closes; `file_transform_result`
reports confirmed counts and transfers the output lease. A file write
result is not a storage-durability guarantee.

`set_error(file_transform_error)` means admission succeeded. It reports
the failing stage, primary typed cause, completed transfer effects, and
any close errors. A native error preserves its request identity, confirmed
prefix, effect classification and stop reason. Cancellation before the
next useful stage yields the explicit stop reason; it never waives
descriptor cleanup. The runtime's fatal provider policy is the ring
integrity diagnostic followed by process abort if a native close does
not retire descriptor ownership.

## Shutdown boundary

`request_shutdown(drain)` atomically seals root publication and notifies the
I/O owner. `cancel` can escalate drain and cannot be undone. This call does
not invoke receivers, stop callbacks, or join agents. Pre-seal publishers
can finish admission. Drain allows the admitted flow's finite useful
descendants and retains its cleanup, I/O, timer and callback paths.
Cancel cooperatively stops ordinary pending CPU work and timers and stops
new useful advancement of the managed flow. Committed native operations
retain their normal effect/retirement rules. Started work can delay
shutdown if a user callback, timer, or native request does not complete.

Once flow and scope obligations retire, the runtime closes the resource
gates, detaches arena returns, drains native commands and callback
acknowledgements, seals notifier acquisition and waits for existing
publisher guards. Only then does I/O retirement tear down the wake poll,
ring, and event descriptor. `when_quiescent()` is independent of the
flow count; it completes on the coordinator after execution quiescence,
or inline for late observers. It proves neither joined threads nor arena
reclamation. Identifiable self-dependencies fail with `self_dependency`.
An accepted operation must not arrange an indirect wait that requires
its own completion. `join()` returns `would_deadlock` from a required
agent, or `joined` after external thread joining/driver detachment.
It does not itself request shutdown.

Output leases can survive runtime join and destruction. Their subsequent
release is offline and cannot access an I/O agent or recycled notifier.
The independent reclamation domain reclaims eligible arenas on its
explicit maintenance path. Account and lease backing remain caller-owned.
