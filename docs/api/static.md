# STATIC profile contract

This reference binds the caller-storage, exceptions-disabled profile in
[Sched-Flow revision 1.1](../../specs/sched_flow.spec.md) §§3, 6, 13, 14 and
34. STATIC uses the same execution protocol, typed outcomes, environments,
completion placement and effect boundaries as the facilities it supports.
It does not change the required exception-enabled HOSTED build.

## Installed interface and inventory

The installed feature manifest must identify STATIC, the exceptions-disabled
mode, the enabled facilities and providers, and each provider's supported
agent modes and resource requirements. The consumer's configuration and
linked artifacts must agree on manifest settings that affect declarations,
layouts or inline definitions. Availability of a header alone does not
advertise a capability. Enabling exceptions in a consumer does not relax a
STATIC component's constraints.

`enabled_profiles` contains `STATIC` for the supported restricted forms,
with `partial_modules.STATIC.exceptions` set to `false`. `profile_revision`
names the specification revision that defines those forms. The per-module
entries describe the supported forms; the installed targets and provider
entries determine which provider-specific facilities are available. For
example, the managed forms and agent modes are listed under `RT` only when
the package includes `sched_flow::runtime`. This inventory is published
with `implementation_status: "partial-implementation"`.

The following inventory is required for STATIC. A facility is supported for
the restricted forms listed here, and all composed senders, schedulers,
environments and providers must satisfy the same restrictions.

| Area and public headers | STATIC facilities and restrictions |
|---|---|
| Core: `<sched-flow/execution.hpp>`, `<sched-flow/stop_token.hpp>` | R10-NC23 CPOs, concepts, traits, queries, domain hooks and stop support. `just`, `just_error`, `just_stopped`, `read_env`, `then`, `upon_error`, `upon_stopped`, `let_value`, `let_error`, `let_stopped`, `into_variant`, `stopped_as_optional`, `stopped_as_error`, `starts_on`, `continues_on`, `schedule_from`, `on`, `when_all`, `when_all_with_variant`, and core `bulk` use stable typed storage. Shared-result `split` requires explicitly supplied cache, source-state and subscriber backing. |
| Manual: `<sched-flow/hosted.hpp>` | Inline scheduler, manual execution context and caller-driven run loop via `get_static_scheduler()`; see [caller-driven execution resources](hosted.md). Ready and timer links live in operation states; controls live in caller-owned contexts. Manual execution and clock advancement are explicit. `finish()` persists and drains accepted run-loop work. A standalone hosted fixed-thread pool is not part of this inventory. |
| Structured: `<sched-flow/ext/scope.hpp>`, `<sched-flow/ext/cleanup.hpp>`, `<sched-flow/ext/time.hpp>` | `simple_counting_scope`, `counting_scope`, tokens, `nest`, `close`, `join`, and checked caller-backed forms of `spawn` and `spawn_future`; `write_env`, `unstoppable`, `finally`, `finally_always`, `with_resource`; timed scheduling on a STATIC timed provider, `when_any`, `timeout_after` and bounded-stack repetition. Reserve child, callback-tail, timer, delivery and release capacity according to the particular operation. |
| Managed: `<sched-flow/runtime.hpp>`, `<sched-flow/memory.hpp>`, `<sched-flow/cpu.hpp>`, `<sched-flow/io.hpp>`, and enabled provider headers | Checked runtime creation, scheduler access, root and bounded descendant admission, arena/account/lease operations and checked reclamation, shutdown, `when_quiescent` and external `join`. CPU, timer and native-I/O operations require a STATIC-capable provider and the listed capacity and retirement profile. Every advertised managed operation must retain its normal stop, partial-effect and cleanup contract. |

`sync_wait` and `sync_wait_with_variant` are outside this inventory: their
selected error mapping can rethrow. The policy-bearing BULK extension,
public QUEUE, ERASED, TRY-SCHEDULE, TRANSPORT and advanced native features
are outside the baseline STATIC inventory; a provider may only advertise
such a combination under a separately documented and verified contract.
There is no coroutine or implicit interoperability fallback.

The [outcome-preserving handoff](handoff.md) currently requires hosted
connection with exceptions and independently allocated packet storage.

The optional [ERASED checked connection](erased.md) is available in
exceptions-disabled consumers without advertising ERASED as a baseline
STATIC facility. The [BULK serial fallback](bulk.md) likewise supports
exceptions-disabled callers through the checked core connection with
nonthrowing compositions.

The installed partial execution module advertises the exceptions-disabled
forms of `just`, `just_error`, `just_stopped`, `read_env`, `then`,
`upon_error`, `upon_stopped` and `sender_adaptor_closure`. It also
advertises checked caller-backed forms of `let_value`, `let_error`,
`let_stopped`, `starts_on`, `continues_on`, `schedule_from` and `on`.
See [checked core connection](#checked-core-connection) and
[inline senders and continuation adaptors](execution.md#inline-senders-and-continuation-adaptors)
for their capture and dispatch constraints, including A2's exact environment
types for typed signature discovery.

The partial execution module also advertises checked `when_all` and
`when_all_with_variant`, nonthrowing core `bulk`, and a separate checked
`split` binding for cache and shared predecessor state. See
[fan-in, shared results and indexed work](fan.md#caller-backing) for the
split requirements query, checked binding and subscriber backing.

### Nonthrowing operations and user code

Factories, checked preparation, `connect`, `start`, receiver completions,
progress entry points and destruction in the STATIC inventory must not
throw. Constrain the actual expressions and cv/ref categories used under
the transformed sender and effective receiver environment, including:

| Where | Expressions that must be nonthrowing when used |
|---|---|
| Factories, composition and delivery | Capture, copy/move, conversion, result materialization and destruction of owned senders, receivers, callables, values, errors, tuples and variants. Borrowing does not waive the referent's lifetime requirements. |
| Protocol and customization | Environment/query lookup and required result construction, domain transforms, allocator and stop-token queries, scheduler operations, child connection/start, completion invocations, and stop registration, notification and deregistration. `noexcept` deregistration can still wait; protected agents require certified retirement or an independent reserved retirement service. |
| Core callables | `then`, `upon_error`, `upon_stopped`, all three `let_*` handlers including returned sender construction and connection, indexed `bulk`, and any invoked adaptor closure or customization. |
| Structured and managed callables | Scope wrappers and completion tails, acquire/use/release factories and their returned senders, repetition factories, cleanup and destruction, managed stage/kernel calls, provider callbacks and configured diagnostics. |

Reject potentially throwing expressions by constraints or a focused
compile-time diagnostic, including expressions only exercised on a deferred
or error path. Do not blanket-add `std::exception_ptr` for paths removed by
these constraints. Typed errors, including native failures, remain typed.
Signatures, stop behavior, channel placement and ownership follow each
factory's documented contract under the STATIC constraints. An opaque
third-party sender or provider must explicitly support this resource and
lifetime contract; `noexcept` alone does not certify heap-free behavior.
User code may allocate only under its own explicit policy; the library
does not allocate on its behalf. User payload allocations are distinct from
library storage and must be charged or explicitly outside the declared
managed boundary.

## Sizing, binding and checked preparation

Core composition can use ordinary typed objects for both sender and state:
the requirements for a concrete connection are `sizeof` and `alignof` of
`execution::connect_result_t<S, R>` for the exact sender/receiver categories
that will be connected. A fixed state can embed children and result
alternatives; dependent children and repetition iterations are constructed
in place when needed. Size for all declared alternatives and simultaneously
live records, including start guards, not the most likely outcome. Construct
immovable states directly in their final slots; they must never be relocated.

A caller-backed boundary must expose two nonthrowing operations: a
requirements query and a checked construction/binding operation. These
are semantic signatures; concrete state types can be opaque.

| Boundary | Query inputs and output | Checked operation and output |
|---|---|---|
| Raw storage for a typed connection | Sender and receiver types/categories with effective environment → operation bytes and alignment | Mutable byte span plus sender and receiver → `std::expected` of a unique destruction owner or a storage error |
| Shared, manual and structured resources | Selected types, capacities and configuration → required per-region bytes and alignment | Backing regions and matching configuration → an owner, or a checked sizing/binding error |
| Eager `spawn` and `spawn_future` | Source, effective environment and relevant storage limits → operation, association/tail and, for futures, result storage requirements | Backing and source → accepted status for `spawn`, or a unique future sender for `spawn_future`, or a checked preparation/acceptance error. Success may complete inline. A failure from this checked boundary has not started the source. |
| Managed runtime | Immutable `runtime_config`, provider selection and agent mode → backing layout and separate native/control-resource plan, or `initialization_error` | `make_runtime(runtime_config const&) noexcept` takes these choices and caller bindings through configuration → `std::expected<runtime_owner, initialization_error>` |

For fixed object types the requirements query may be a type trait. For
runtime-sized layouts, queries return either requirements or a typed error
and report all required regions, including the minimum control reserve.
Sizing is not a reservation: shared capacity can change before checked
binding or later useful-work admission. The public reference for each
factory must state which of these boundaries can fail, the error result or
completion used there, and which owner may reclaim each region.

Each layout identifies the required regions, their minimum byte extents
and alignments, and the count/stride for any repeated allocation unit.
The query accounts for padding, over-aligned alternatives, bookkeeping and
alignment/size arithmetic overflow; it acquires no resource or capacity,
runs no user callback, and does not start work. A contiguous implementation
may describe regions by aligned offsets from one suitably aligned base.
If the result depends on the target ABI, configuration or provider, use the
requirements from the same configuration and installed artifacts; there is
no stable byte-layout promise across builds.

Bind writable, nonoverlapping regions. Check the actual extent and base
alignment of each required region, region overlap within the binding,
configuration and provider compatibility, and overflow in range and slot
arithmetic before constructing into supplied storage. A zero-byte,
unneeded region need not be provided. Caller supplies exclusive access to
the bound bytes for the binding's lifetime; it cannot bind a region already
in use by another owner. A span does not transfer ownership of the bytes.
Do not silently round a misaligned address, rely on incidental excess
capacity or borrow a global allocator. An allocator query does not authorize
fallback allocation; if an allocator is accepted at a STATIC boundary its
source must be an explicitly supplied bounded region, and the reference must
state query timing, propagation and allocation-failure behavior.

Checked preparation failures identify at least the failure category and the
affected region, field or resource. Distinguish invalid configuration or
arithmetic overflow, short backing, misaligned backing, incompatible or
unsupported bindings, exhausted reservation and native setup failure.
Error transport must not allocate. Failure returns no live prepared state,
does not call a receiver or start an operation, and releases any acquired
reservation. In particular, layout rejection leaves sender/receiver captures
untouched; failure after construction has begun destroys each constructed
object and documents which arguments may have been consumed. The caller may
retry with corrected backing and valid inputs. Treat ordinary rejection as
an error result, never as termination.

The R10 `connect` CPO still returns the operation state, not a status. Its
STATIC overloads construct without a fallible backing acquisition; an
overload that needs a checked resource must receive an already bound
resource or use a separate checked boundary. State acquired explicitly
before `start` may fail via that boundary; this failure does not establish
scope or runtime quiescence. After `start`, a useful-work admission failure
uses the sender's declared completion channel (`set_error` with a typed
capacity error for capacity exhaustion), rather than changing `start` to
return a status. Preserve facility-specific rejection rules, such as a
closed scope's rejected `nest` completing stopped without starting its
child. A rejected started operation completes once through its existing
receiver state.

### Checked core connection

Include `<sched-flow/static-connect.hpp>` and link `sched_flow::core`.
The following APIs are in `sched_flow::execution`:

| API | Contract |
|---|---|
| `static_connection_requirements<S, R>()` | `constexpr` and nonthrowing. Use the exact sender and receiver types and categories (`S` and `R` for rvalues, references for borrows). Returns `std::expected<static_storage_requirements, static_storage_error>`; successful requirements give conservative `bytes` and required base `alignment`. Performs no queries on runtime objects. |
| `static_operation_storage(span)` | Noncopyable, caller-owned descriptor borrowing the mutable span. Keep the descriptor outside that span and keep both alive through retirement. |
| `try_prepare_static_connection(storage, sender, receiver)` | Checks size, alignment, overlap with the descriptor or input objects, and exclusive binding. Returns `std::expected<static_operation, static_storage_error>` without throwing or starting work. Errors are `size_overflow`, `short_backing`, `misaligned_backing`, `overlaps_storage` and `busy`. A failed check consumes neither argument and sends no completion. |
| `static_operation` | Move-only destruction owner, usable with `execution::start` once. The operation itself stays at its constructed address. `reset` and destruction release facade ownership without waiting. Release is allowed before `start` or at/after terminal delivery. A moved-from or reset owner cannot start. |
| `static_operation_storage::idle()` | Thread-safe, nonblocking observation. True means no binding is live and previous control destruction and callback pins have retired. It is not a reservation: the prepare call claims the binding. |

For example, given a nonthrowing receiver type `receiver` and its result storage:

```cpp
namespace ex = sched_flow::execution;
auto work = ex::just(7) | ex::let_value([](int& n) noexcept {
  return ex::just(n + 1);
});
constexpr auto needs = *ex::static_connection_requirements<decltype(work), receiver>();
alignas(needs.alignment) std::array<std::byte, needs.bytes> bytes{};
ex::static_operation_storage storage{bytes};
auto operation = ex::try_prepare_static_connection(storage, std::move(work),
                                                   receiver{/* result storage */});
if (operation) {
  ex::start(*operation);
}
```

The boundary adds a private forwarding storage property to the receiver
environment. Other queries still use the original receiver environment
and the adaptor's usual overrides. Every applicable capture, transform,
connection and deferred result construction must be nonthrowing under
that environment. Use the checked boundary once for the whole known
composition; it sizes both scheduling and predecessor states plus the
largest possible selected dependent branch. A branch constructs directly
in the reserved bytes. The library acquires no heap storage, registers no
extra callback and starts no extra thread. A terminal receiver may
destroy the destruction owner and continue to use borrowed payloads
through the callback. Scheduler resources and bytes stay live until
retirement; a provider's own outstanding work or stop registrations
retain their normal lifetime requirements.

The partial implementation accounts for the listed execution adaptors,
all children of a checked fan-in and nested variant normalization,
their nesting through continuations and environment overlays, and
ordinary typed leaf operations such as the inline and manual schedulers.
An opaque operation can use its own inline or independently provisioned
backing. It must not hide an additional connection consuming this
boundary's private reservation; the opaque operation type does not
describe those additional bytes. Separate scope and eager-spawn
resources use their own checked preparation contracts.

### Checked scopes and eager work

The installed [scope extension](scope.md) provides checked scope binding,
checked `spawn` and `spawn_future`, and STATIC `nest` through checked core
connection. Scope control, eager producer and future result storage have
separate lifetimes. Use the scope requirements queries before binding them.

### Lifetime of the backing

The caller controls the bytes; the library owner controls the lifetimes of
the objects constructed in them. A raw-storage connection owner exposes the
actual stable state for one `start` and destroys it exactly once. Destroying
an unstarted state destroys its captures and retires permitted registrations
without submitting work. Destroying a started state early is a contract
violation. A receiver may destroy its state at the terminal invocation
boundary: the producer retires/transfers state references and releases locks
first, and the caller of `start` must allow inline destruction. Any
independently live control, callback tail, native record or result owner must
have its own lifetime and may never access the destroyed state.

For eager scope operations, unused futures, shared results and surviving
leases, destroying the user-facing sender or handle does not release a live
producer or the backing it still references. Scope backing must remain valid
through joined child destruction and callback-tail retirement. Keep runtime
execution backing through execution quiescence, agent retirement and join;
keep separately referenced control identity until the last scheduler handle
releases it, and arena/account backing until its last lease and reuse or
native obligation retires. Borrowed objects and backing regions cannot be
freed, repurposed or reused before their respective boundaries. Physical
backing ownership remains with the caller after library destruction.

## Managed accounting, control and close

Backed capacity includes payload and scratch arenas, operation and frontier
metadata, queue and timer records, results and delivery, and provider
publication, cancellation, retirement, cleanup and finalizer records. Size
administrative pools separately from useful-work pools; startup rejects a
configuration that cannot support its declared concurrent obligations.
Caller backing can contain both pools, in separately budgeted slots.
Native handles, kernel ring mappings, thread stacks and synchronization
objects provided by the OS are separate native resources. Caller memory
for a descriptor or ledger does not supply the actual native resource.
Account for explicitly authorized native resources and any mappings in
the appropriate resource budgets, separate from caller-backed object bytes.

At acceptance, atomically reserve every lifetime resource required for
the next safe release point, or reserve none. The reservation includes a
bounded frontier, descendant rights and independently reachable delivery,
stop, settlement, cleanup and close paths. Do not wait holding a subset.
Charge unique retained reusable capacity plus outstanding promises against
the same retention cap (`U + R <= B_retention`); account for actual slot
capacity including rounding. Materialization transfers `R` to `U`; copying
or slicing a lease cannot charge the unit a second time. Keep idle backing
in the allocated-capacity account even when it is not retained. Additional
useful work beyond the frontier needs a new authorized reservation and can
fail through its declared error; already owed cleanup cannot depend on it.

Once close starts, it cannot fail merely because capacity is exhausted.
Seal the relevant gates, preserve pre-seal publishers and admitted
descendant/retirement rights, and drain using preexisting control records,
notification paths and finalizer ownership. In particular, application
exhaustion cannot deny scope close, manual/run-loop finish, runtime
`request_shutdown`, or an admitted resource-close operation. A close sender
or deferred close-delivery path must reserve everything it needs before
start, including independent access to its completion scheduler. For a live
resource with mandatory release, reserve the release path before acquiring
that resource. Scope `join` prepares its deferred-delivery path before
start and does not implicitly close the scope. A started join establishes
scope quiescence even if delivery subsequently returns its declared
scheduler error; saturation of useful-work slots cannot deny the reserved
delivery path. Independent observers such as `when_quiescent` may fail to
prepare their own observation, without starting close, impeding close already
in progress, or claiming quiescence. A native close error follows the
provider's effect and recovery-owner contract; it does not license early
reuse. Capacity independence is not a time bound: quiescence still depends
on the progress and retirement of already accepted obligations.

## Managed provider and execution-agent binding

`runtime_config` must explicitly select an ownership mode. The same
managed-work, shutdown and retirement semantics apply in both modes.
Runtime creation does not try the other mode if the requested one fails.

| Mode | Authorization and startup | Progress and shutdown responsibility |
|---|---|---|
| Runtime-owned | Caller explicitly authorizes each role/count, provider and required native resources as part of configuration. The runtime starts only these execution agents and owns their native handles. Creation needs a status-returning native start path; it cannot depend on catching an exception from thread construction. | Runtime-owned agents progress their configured lanes, including retirement after the useful-work seal. The external coordinator joins those agents. A scheduler handle never keeps them running. |
| Caller-driven | Configuration binds the required roles to caller-driven provider lanes with stable registration backing. The runtime creates no threads in this mode. The caller supplies and retains execution agents or advances the lanes directly. Successful startup makes lanes ready to be driven; it does not require waiting for a future drive call. | The provider exposes nonthrowing drive entry points naming the lane and a work limit, returning whether progress was made, no work was currently eligible, or the lane was retired. The binding declares lane exclusivity, wake/wait obligations and any role affinity. The caller must keep required lanes making progress through quiescence and prevent further access after lane retirement. External `join` waits for runtime execution retirement and driver detachment; it does not join threads the caller owns. |

Bind or configure all lanes needed for accepted work: CPU workers, each I/O
shard owner, timer progress, and required management, callback-retirement
and reclamation roles. A role can share an agent only if the provider
establishes that a permitted blocking call cannot starve independent
control progress; generic callback retirement must not depend on execution
capacity occupied by blocking native management calls. A provider contract
identifies control capacity, allowed native acquisitions, the trigger or
wake mechanism for each progress obligation, and retirement/detach
conditions. No thread, mapping, heap fallback or extra service may be
acquired implicitly. Ordinary execution may acquire native resources
explicitly called for by a selected operation within its provider limits
(for example a file descriptor), with retirement records reserved first.
No directory opens, registrations or OS threads are inferred from the
presence of spare caller bytes.

For the managed Linux runtime, the sizing plan includes the CPU and I/O
trace buffers in execution backing and the submission trace buffers in
`runtime_control`. `metrics()` samples a live runtime, including after join.
`drain_trace()` copies into a caller-owned output span separate from runtime
backing. Neither starts a collector or acquires a native resource. The
optional hardware sampler is a separate caller-owned object. Its
management-thread collection and explicitly enabled native resources have
separate lifetimes and budgets. See
[managed-runtime observability](runtime.md#managed-runtime-observability).

Startup is a transaction. Validate policy fields, mode and capabilities,
backing layout and minimum control capacity before publishing any handle.
Construct records in place, acquire authorized native objects and register
or start the required lanes. Any agent started during initialization may
only perform initialization/control work behind a startup gate. Publish
the runtime owner and enable work only when all required lanes and
resources are ready. An agent must acquire the publication before it can
observe bindings or accept work. A caller-driven lane cannot accept work
through a partially bound runtime.

On failure, keep the work gate closed. Stop and wake started agents, cancel
and retire any setup-native obligations, and join only the agents actually
started. Unregister only the established bindings; caller-owned agents are
never joined or destroyed by the runtime. No external drive call may be
required to unwind startup; any setup work that needs cleanup must have an
initialization-owned path. Release native dependencies in reverse dependency
order after their users and callbacks retire, destroy only constructed
records, and release caller regions back to the caller. Report the stage
and role/provider/resource in `initialization_error`, including a native
status when applicable. Return no runtime owner until unwind is complete;
reuse of backing must be safe when a failed call returns.

`request_shutdown` only seals/records/notifies; it must not block or call
unbounded user cleanup inline. `when_quiescent` proves execution quiescence,
not thread joining or arena reclamation. `join` is an external coordination
operation and must not run on an agent needed by the protocol. In
caller-driven mode the caller can continue driving to retirement before
joining, or keep external driving agents active while an external
coordinator joins. Runtime owner destruction requires joined execution
resources or the explicitly unused state and does not hide a blocking
join. Do not release independent lease or scheduler-control backing at
join while its holders still exist.

## Implementation conformance checks

- Compile an installed consumer with exceptions disabled for every
  advertised combination; exercise both agent modes. Reject throwing
  capture, invocation, customization, registration and destruction paths.
  Check typed completion signatures for error-only and deferred branches.
- Exercise exact-size and over-aligned backing, one-byte-short and
  misaligned regions, overlap and arithmetic overflow. Assert checked
  failure before work starts, then retry with corrected backing. Test
  immovable states, unstarted destruction, inline receiver destruction,
  callback-tail retirement, and storage owners retained after join.
- Exhaust useful queues and retention frontiers while closing. Verify
  all-or-none admission, one terminal delivery, continued cancellation,
  callback retirement and native release, and close without a new useful
  slot. Trace library heap usage and agent creation across setup, work,
  close and unwind; verify native resource use against the explicit plan.
- Inject failure after each successful setup step in both modes, including
  a partial set of started agents and a partial set of lane bindings.
  Assert no runtime is published, no live record or native resource is
  abandoned, and backing can be reused. Exercise managed work and shutdown
  with caller-driven progress and with explicitly authorized runtime-owned
  progress against the same retirement conditions.

### Installed acceptance probe

Run `ctest --preset gcc -R '^sched-flow.static-installed-consumer$' -V`
after building the package, or use the `clang` preset. The probe relocates
an install, checks the advertised forms, and compiles the consumer with
exceptions disabled. On Linux/glibc LP64 it audits the portable core,
manual scheduling, checked scope/cleanup/time and caller-backed memory.
When the installed package includes `sched_flow::runtime`, both agent
modes must pass startup unwind and development work. Those tests verify
that backing can be rebound and cancel with CPU, I/O and observer queues
full. Drain tests cover the checked `transform_file` affine sender and an
application-declared FILE → VES → WRITE plan. The declared plan exhausts
retention, retries, and seals roots after its read while the vector
descendant is pending. The tests verify cleanup, file readback, retained
outputs and scheduler handles used after the owner has been destroyed.
The portable tests check exactly one expected terminal delivery, including
completions with no value arguments.

The audit counts calls from the consumer and the linked Sched-Flow
archives to the C heap APIs and ordinary, array, aligned, sized-delete and
nothrow C++ allocation/deallocation forms. It also interposes `pthread`
creation, join and detach, including requests made through `std::thread`.
Positive controls exercise those hooks. Caller-supplied storage and the
test's external joiner are provisioned outside protected runtime work.
Startup allows precisely the runtime's declared agents, the ring and
its notifier; caller-driven startup creates no agent. Work and shutdown
require zero heap calls or fresh agents. The audit checks retirement of
the ring, notifier and accepted file descriptor, and detects first-party
mapping calls. GNU linker wrapping does not observe heap calls internal
to shared dependencies, direct system calls or kernel allocations.
Liburing's queue open/exit records cover the ownership of its mapping
bundle; the probe does not count mappings inside liburing or thread stack
allocations inside the OS.

The installed tests exercise capability-only and explicit development
startup with the configured liburing version. For named cases, provision
the [A3 qualification fixture](../platforms/lab-inventory.md#polling-profile-qualification),
configure with `-DSCHED_FLOW_TEST_NAMED_URING=ON`, and run
`ctest --preset gcc -L '^named-uring$' -V`. Test provisioning checks the
tuple and supplies it to the caller-driven and runtime-owned cases. Both
complete the same audited workloads without the development override.
