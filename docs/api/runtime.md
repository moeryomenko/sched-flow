# Managed Linux runtime

Include `<sched-flow/runtime.hpp>` and link `sched_flow::runtime`:

```cmake
find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)
target_link_libraries(app PRIVATE sched_flow::runtime)
```

The target is installed on Linux x86-64 with supported GCC or Clang GNU
drivers when `SCHED_FLOW_BUILD_URING=ON` and the exact liburing version is
configured. The runtime checks the same live ring capabilities and liburing
version as the [FILE provider](files.md#starting-and-driving-the-provider).
Leave `kernel_release` and `kernel_build` empty for capability-only startup.
Supply both strings to require exact matches to the running kernel.
`development_probe` remains available and requires both strings to be empty.
There is no blocking, scalar, or alternate-provider fallback.

## Checked setup and ownership

`runtime_requirements(config)` validates the immutable agent and provider
choices and returns one execution region's byte size and base alignment,
plus the native plan (thread count, ring entries, and descriptor counts).
It also reports the separate control region's size and alignment and the
ordinary CPU, I/O and observer slot counts and the managed FLOW frontier.
It acquires nothing. Construct
a distinct `runtime_control` in typed caller storage. Pass the control
and writable execution span in the same `runtime_config`. Runtime sizing
is tied to the installed ABI.

`runtime_storage` names a configured `memory::root_account` and a started
`memory::reclamation_domain`. Applications using `transform_file` also
bind two different ready `memory::arena` records prepared on that account
by the domain. The application explicitly sizes and prepares those arenas
using the [arena API](arena.md); the runtime detaches each bound arena's
return gate before notifier retirement. For a general FLOW submission, the
account also accepts caller-managed leases and independent reuse-unit
reservations. The domain tracks allocated arena capacity; applications
budget separately provisioned payload backing, and the account charges
its reserved/retained units. No mappings, maintenance agents or payloads
are inferred from the runtime binding. Keep records, backing, account
and domain alive through independent reclamation.

| Choice | Startup | Progress and join |
|---|---|---|
| `caller_driven` | Declare `authorized_threads = 0`. Bind all three lanes to the startup thread, whose affinity must already consist of exactly `cpu`. Startup initializes the ring on that thread and does not invoke external progress or create any thread. | The starter calls `drive(io, limit)`, `drive(cpu, limit)`, and `drive(retirement, limit)` regularly, including during shutdown. Drives are exclusive and may not reenter. `retired` permanently detaches the lane; stop driving it. `idle` means no eligible work in the sampled turn; call again because of external submissions, time, or native completions. A zero limit does no work. All lanes must stay eligible to progress. An external coordinator can wait concurrently; the starter may join only after all lanes retire. |
| `runtime_owned` | Declare `authorized_threads = 3` and an allowed CPU. The runtime starts exactly one pinned CPU worker, one independent callback-retirement agent, and one I/O owner. The retirement and I/O threads inherit the starter's affinity mask. No agent starts useful work before the startup gate opens. | The CPU agent parks via the fabric. The I/O owner uses the ring notifier and periodic steady-clock progress; the retirement agent polls its reserved lane. `drive` rejects external calls. External `join` joins those three handles only. |

Managed task, vector and file-transform CPU completions publish their
results before notifying the I/O owner. The ring checks the persistent
results before parking and returns to the runtime to rescan after draining
a notification. The live ring owns the wait and uses the earliest queued
scheduler deadline, native deadline, or external progress check. With no pending
deadline or external progress obligation, it waits for a notification or
completion. Managed work, adaptive prefetch, configured arenas, and shutdown
keep a bounded recheck for transitions that can occur without a notification.
A native wake or a transient `EINTR`, `EAGAIN` or `EBUSY` retry returns to
bounded service phases. The retirement lane waits for callback destruction
requests or shutdown through its persistent atomic wake. I/O teardown can
back off after execution is sealed. Each producer's notification tail uses
runtime state that lives through worker join. Shutdown seals and drains the
notifier gate before closing the provider. The I/O owner can release a
completed kernel during the notification tail.

### CPU placement

`runtime_config::cpu_policy` selects worker placement at startup. The default,
`runtime_cpu_policy::single_cpu`, uses the explicitly selected CPU and the
agent counts above. The other policies require `runtime_owned` mode.

- `one_worker_per_core` takes one logical CPU from each selected physical
  core. It prefers `cpu` for its core and then the lowest selected CPU
  number on each other core.
- `one_worker_per_logical_cpu` starts a worker on each selected logical CPU.
  Siblings share one active-work permit per physical core in both policies.
  Workers on distinct cores can execute concurrently.

An empty `allowed_worker_cpus` uses the intersection of online CPUs and
the caller's effective affinity. An explicit set must contain `cpu` and
contain unique CPU IDs from that intersection. The span is borrowed only
during each requirements or startup call. Keep the affinity and topology
consistent between the two calls and through join. The runtime rejects
unavailable sibling or last-level cache information and supports up to 256
selected workers. Set `authorized_threads` to the selected worker count plus
the two existing I/O and callback-retirement agents. With either opt-in
policy, use the backing size and alignment returned by
`runtime_requirements` or `runtime_requirements_fixed_cpu`. The layout reports
the eligible logical CPU count before worker selection and the number of
distinct last-level cache-sharing groups represented by the workers.

Runtime-owned mode accepts optional `io_cpu` and `retirement_cpu` placements.
Each specified CPU must be online and in the starter's effective affinity.
The returned layout identifies requested pins, which startup confirms against
the threads' effective affinity before publication. An empty field leaves
the corresponding agent with inherited affinity. A rejected CPU or native
placement error identifies the affected agent in `initialization_error`.

Both startup paths validate topology before publishing the runtime. In
runtime-owned mode, each CPU worker is pinned and checked before any starts
work. The kernel capability certificate uses the intersection of the workers'
supported instruction sets. Startup failure joins every started agent before
returning. Shutdown waits for every CPU worker to retire before publishing
quiescence.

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
  The single-CPU fabric has one active CPU permit and eight ordinary queue
  slots. Four additional slots are reserved for managed nodes. Its ledger
  observes modeled segment traffic by default. Fixed admission and the
  optional prefetch controller operate within the same slot and permit limits.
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
  Ordinary sender compositions may use the scheduler operations;
  they do not acquire a managed frontier.
- Both managed entry points share one live flow slot, one reserved vector
  or task handoff slot, and one reserved native transfer slot. A general
  plan can declare 16 nodes, 64 edges, 64 accesses, 16 live and future
  resources combined, and two owned buffered FILE descriptors. FLOW
  routes in this provider have class ID and target ID `0`: the CPU's
  normal class, buffered FILE on I/O shard 0, and coordinator control.
  Up to four ready CPU and FILE nodes can be in flight, with one native
  transfer at a time. Control nodes execute on the I/O owner and use no CPU
  queue slot. Independent nodes can overlap and need not follow declaration
  order. There is no NET, STREAM, TRANSPORT, direct I/O,
  durability-fence stage, or runtime queue for waiting flow roots.

## Fixed CPU admission

Pass a `runtime_fixed_cpu_profile` by value to
`runtime_requirements_fixed_cpu(config, profile)` and
`make_runtime_fixed_cpu(config, profile)`. The configuration, caller backing,
startup checks, ownership and join rules are the same as for `make_runtime`.
The runtime copies the profile into its admission ledger during construction;
there is no profile storage to keep alive and no live policy switch.
`runtime_requirements` and `make_runtime` continue to select observe mode.
The installed `RT.facilities` lists `fixed_cpu_admission`.

The four dimensions are modeled read lines, write work, irregular accesses,
and prefetch requests. A `rate` is whole modeled units per second; all four
must be positive. A `burst` is a whole-unit capacity and must fit the largest
supported registered segment: at least `{514, 257, 64, 64}` in this build.
Each burst must fit a `uint64_t` after multiplication by 1,000,000,000.
Either fixed-profile function reports `invalid_configuration` for field
`cpu` if the profile is invalid. No agents or native resources start for
an invalid profile.

The root and normal-class buckets both start full and are charged at
segment commit. Insufficient credit defers execution until monotonic refill;
caller-driven runtimes still require CPU turns, and owned runtimes use
their worker's timer. Segment permit return and cancellation do not refund
committed traffic. This profile does not charge plain scheduler submissions
or runtime task callbacks, and does not change application queue capacities,
I/O admission, callback retirement or reserved cleanup. The modeled work
does not measure hardware traffic.

In both observe and fixed mode, the worker checks a managed vector's stop
source at commit, independently of I/O lane progress. A stop observed
there prevents spending or running the segment. If cancellation is
observed after commit, any charge and effects already incurred remain.
Cancellation cannot change a productive vector result after the worker
freezes it; the coordinator can still cancel useful stages that follow it.
Managed FLOW and `transform_file` retain the first published cancellation
reason across lanes. Shutdown takes precedence when both shutdown and
per-operation stop are observed together; a later stop does not replace
the recorded reason.
This also applies when the CPU worker sees stop and bypasses a useful
task before the coordinator sees either source. An outcome returned by
a task callback is recorded as returned; a callback's own stopped
result does not establish a cancellation reason.

In `runtime::metrics()`, `cpu->root_token_credits` is the latest published
root balance in fixed-point credits (one modeled unit is 1,000,000,000
credits). It does not project refill through the time of the metrics read.
`cpu->modeled_traffic` reports the ledger's observe-mode shadow counters;
fixed-mode spending is not included in those counters.

## Application-declared managed flows

To run a native provider task with an explicit unload gate, see
[managed CPU task providers](provider.md).

`runtime::try_submit(plan, stages, files, completion, stop)` takes the
existing [FLOW description](flow.md) unchanged. `stages[node_id]` binds
that node to an execution action. Submit nodes and edges in any order;
node IDs remain their original indices. The binding is one of:

| Binding | Authorized route | Arguments and placement |
|---|---|---|
| `runtime_task_stage` | CPU or control | A bounded, nonthrowing callback receives the original node ID and a borrowed `flow::stage const&`. On CPU it runs under a fabric permit on the worker; on control it runs on the coordinator. Report success, failed or stopped. |
| `runtime_vector_stage` | CPU | A registered kernel certificate from this runtime and indices into the node's input, output and optional probe-start access ranges. VES uses the exact declared slices and its existing segment admission. It reports invalid kernel bindings as a node failure. |
| `runtime_file_stage` | I/O | An index into the submitted FILE descriptors, an access index in the node, a positional offset and optional absolute deadline. READ is exact and needs a writable access; WRITE writes the complete readable access. Results come from the native owner and retain committed effect information. |

Validate descriptors with `runtime_file::inspect` before submitting. Known
overlapping positional accesses on the same descriptor index need an
ordering path when either writes; independent aliases of an open file
remain the application's responsibility. Native descriptors close
after all graph nodes retire, including cleanup. The close reservations
are independent of application scheduling and each close error is
reported separately.

Submission returns a `flow::flow_handle` on acceptance or `flow::flow_error`
otherwise. FLOW validates the graph, storage, route, range, access hazards,
bindings and future promises; the runtime additionally validates the
action and file bindings. Rejection starts no node, sends no completion,
and leaves file ownership and FLOW transfers unchanged. On acceptance
the runtime copies the plan and action records, owns the descriptors and
holds the declared leases and promises. No heap is allocated and no caller
drive is required during submission. Keep callback contexts and the stop
source alive through completion. Keep all lease records and backing alive
through their final release. Serialize external accesses to transferred
leases and to file descriptors through submission.

Accepted nodes become eligible only after FLOW publishes their
prerequisites. `require_success` skips a successor on failure or stop;
`after_terminal` permits cleanup or other declared continuations. A
cleanup node still follows its stated edges on cancel. Callbacks may use
their authorized ranges until they return; they must not save the stage
or borrow past the invocation, block a runtime lane, or await another
resource while holding an active permit. Shared callback contexts must
synchronize accesses that can run concurrently. Cross-resource transitions are
edges; the runtime settles the CPU permit or retires the native request
before authorizing the next affected node. No node can append new nodes
or obtain a fresh public association during drain.

The I/O owner decrements dependency counts after terminal publication and
selects from the ready-node bitmap. It retains each active stage until the
native completion or CPU result arrives. Each CPU callback publishes its
own completion bit before notifying the owner. The owner acquires that
bit before reading the result or recycling its execution slot. The FLOW
gate validates hazards and materializes leases before publication to an
execution domain. Permissions, modeled traffic and device capacity still
come from the existing admission paths.

A useful node failure with a declared downstream `after_terminal` path
follows that path's dependency rules. Other useful failures request graph
cancellation. Queued and running useful nodes receive cancellation, active
stages drain, and cleanup remains eligible under its declared dependencies.

Completion runs once on the I/O owner after all node and native close
obligations. It can race a successful submission's return. The callback
gets the original flow identity, node outcomes in declaration order,
materialized future leases and close results. Spans are valid only in
the callback. Move out the future leases to retain them; unmaterialized
entries are empty. Status and effects determine whether data is valid.
The scope association remains live through callback return, so waiting
for this runtime's quiescence from the callback would be a dependency
cycle. The optional `inplace_stop_token` requests cooperative cancellation
of only this flow; it does not seal roots.

The [installed consumer tests](../../tests/runtime/consumer/flight.cpp)
show a mixed native/vector plan and a separate graph with an EOF failure,
a skipped write, and a cleanup edge.

## Managed-runtime observability

`runtime::metrics()` and `runtime::drain_trace(lane, output)` are
nonthrowing, allocation-free operations. Use a live `runtime` reference;
serialize its destruction against observation. Concurrent calls and
observations during shutdown or after `join()` are supported. Output records
are values; trace flow handles are identities for correlation, and own no
flow backing.

- `runtime_metrics` samples the live root retention account, active FLOW
  count, reserved managed slot, CPU fabric and admission ledger, and device
  permit/byte ledger. A CPU publication or retention cap change overlapping
  the bounded copy can leave that sample empty. Readers acquire no
  scheduling or admission lock, and owners never wait for them.
  Each ledger sample is exact when present; the results do not form one
  transaction across owners. `active_flows` excludes receiver callbacks
  after FLOW retirement; `managed_slot_occupied` includes the callback tail.
  `runtime_cpu_usage` reports occupied slots, active permits, deliveries,
  root token balances and declared traffic charged by CPU admission.
  `runtime_cpu_charge` separates modeled read lines, write work, irregular
  accesses and prefetch requests. A root token credit is one billionth
  of the corresponding modeled unit, in the same order. No value estimates
  physical cache or DRAM traffic. `runtime_device_usage` reports held
  request permits and bytes, including admission before SQ commitment.
- `runtime_offer_metrics` covers each `try_submit` attempt and every start
  of `transform_file`, including offers rejected after root seal. Late
  starts on sealed or stale sender handles complete with `closed` and
  record the rejection in the independently retained runtime control.
  Ordinary CPU scheduling, standalone I/O timers and quiescence waits do
  not count as managed FLOW offers. The offer totals and histograms do not
  depend on the trace. `validating` counts offers in synchronous admission.
  `runtime_unfinished_offer` gives the accepted slot's offer ID and age
  since arrival, including the receiver callback tail. Its sample can be
  empty if the slot changes during observation. The offer counters and
  individual histogram buckets are sampled independently; compare totals
  at a quiet boundary. An expired flow is counted once when a FILE node's
  deadline leads to a failed or stopped outcome.
- Latencies use `runtime_latency_histogram` and the inclusive limits in
  `runtime_latency_bounds`. The last bucket has no upper limit. Events
  measured include offered-to-acceptance, offered-to-rejection,
  offered-to-expiration and offered-to-receiver invocation. Dependency
  delay runs from acceptance to the point when all prerequisites permit
  the node. Initially ready nodes record zero; nodes skipped due to failed
  dependencies do not create a readiness sample. CPU queue delay is
  measured per admitted segment from fabric enqueue to eligibility.
  `token_delay` is unavailable because this runtime's CPU policy observes
  charges without throttling by tokens. Device service measures SQ
  commitment to target CQE processing per native request, including kernel
  queueing and observable completion delay. Callback retirement measures
  enqueue of callback teardown to the I/O owner's observation of retirement.
  Downstream delivery measures the interval from the final node's terminal
  state to receiver invocation, including managed FILE cleanup if any.
- `runtime_hardware_metrics` reads only the most recent coherent sample
  published by the optional `runtime_config::hardware_sampler`. The
  runtime does not collect it on an execution or submission path.

Each trace buffer stores up to `runtime_trace_capacity` records. CPU workers
share one buffer, and the I/O owner has its own buffer, in execution backing.
The submission lane
has `runtime_submission_producers` buffers in `runtime_control`. The first
offer from a thread claims its buffer for the generation and records that
thread's nonzero `runtime_trace_event::producer` identity. Slots are never
reassigned during a generation, including after a thread exits. Later
publishers with no slot still update all offer metrics; each omitted event
increments `submission_producer_losses` and the submission lane total.
`drain_trace` copies and removes at most the length of the caller's span.
It visits submission buffers in rotating order and preserves publication
order within each producer. No global submission order is promised.
Contending readers skip a buffer being drained. A full buffer or contention
between CPU trace writers increments the lane's `trace_losses`. A suspended
reader holds no gate that writers take. No protected path waits for the
trace, calls consumers, formats a log, or writes it externally.

Each `runtime_trace_event` contains a monotonic timestamp, runtime owner
generation and offer ID. It carries a flow handle, node index, native
request identity, route/class, policy charge, depth and reason where the
transition has those values. `runtime_transition` distinguishes arrival,
acceptance or rejection, dependency readiness, admission eligibility,
dispatch, CPU or control execution start/end, native commitment and result,
callback retirement, node terminal or skip, release of the flow's references
and receiver invocation. Native execution start is not observable from the
user-space provider; native events report actual request boundaries, and a
multi-request FILE transfer can emit several native pairs. Eligibility
uses the logical request identity with `native_id == 0`, including for
suffixes. Each committed request gets its own native ID. A FILE node's
terminal event carries the authoritative `file_error`, stop reason and
request identity when supplied by the provider. Flow reference
release is independent of physical reclamation or a result lease transferred
to the receiver; use the retention ledger to measure outstanding capacity.

### Optional Linux measurements

Construct a caller-owned `runtime_hardware_sampler`. Call `prepare(config)`
once and `collect()` as needed from a management thread. These functions
may make blocking OS calls; the runtime starts no collector thread. Keep
the sampler alive through all runtime observations. Serialize preparation,
collection and destruction. Keep the mapping and scratch valid through
collection. The sampler object must be outside the runtime's execution and
control backing; `make_runtime` rejects overlap of that object with the
execution region it uses. Keep writable residency scratch separate from all live
runtime backing. `latest()` and runtime snapshots can run
concurrently with collection; an overlapping publication can return an
empty sample. `prepare` returns false for invalid residency backing or a
second successful preparation. Optional event open failures do not fail
preparation or runtime startup. Destruction closes the opened counters.

| Measurements | Scope and source |
|---|---|
| `page_faults`, `minor_page_faults`, `major_page_faults` | Cumulative process counts from `getrusage(RUSAGE_SELF)`. Include unrelated process activity. |
| `mapped_bytes`, `resident_bytes` | Only the page-aligned caller-owned anonymous mapping in `runtime_hardware_config::mapping`. Supply one writable `residency_scratch` byte per page and keep it disjoint from the mapping. A successful `mincore` verifies the mapped extent and reports resident pages. An empty region or syscall failure leaves both unavailable. |
| `reclaim_events`, `compaction_events` | Host-wide allocation stalls (`allocstall_*`) and direct compaction stalls (`compact_stall`) from `/proc/vmstat`, only if `sample_host_vmstat` is set and the relevant keys are readable. They do not measure work done by a particular runtime, thread or task. |
| `cpu_cycles`, `cache_events`, `cache_misses`, `last_level_read_misses` | Cumulative Linux perf events on the thread that calls `prepare`, when `sample_thread_pmu` is enabled. Exclude kernel and hypervisor time. `cache_events` gives the raw generic miss count also present in `cache_misses`. Use each `runtime_pmu_count`'s own timing; `pmu_scaling` gives the timings for `cpu_cycles`. These values do not measure the runtime's other agents. |
| `memory_traffic` | A setup-thread cache-fill traffic estimate from scaled last-level-cache read misses times the reported LLC line size. Empty if the event, timing or line size is unavailable. It is not a DRAM byte count or bandwidth bound. |

`runtime_pmu_scaling::scale(raw)` returns the multiplex estimate
`raw × time_enabled / time_running`. It returns empty when no running
interval is available. Multiplexing cannot recover unsampled short bursts.
Disabled or unavailable measurements stay empty, and a measured zero
stays zero. Software retention and admission charges never fill those
fields.

## Adaptive prefetch for managed probes

Set `runtime_config::adaptive_prefetch` before sizing and startup to
authorize one control: suppress speculative prefetch on selected managed
`probe_u32` stages. Leaving it empty uses the registered kernel manifests
unchanged. Startup reports `invalid_configuration` with
`runtime_field::adaptive_prefetch` if:

- `window` is nonpositive, `dwell` is shorter than one window, or
  `trial_limit` does not cover dwell plus one window;
- `service_regression`, `service_improvement`, or `queue_growth` is
  nonpositive; or
- `minimum_samples` is outside `[3, 32]`.

The policy starts in observation with the registered prefetch setting.
The first successfully published useful managed probe that requests
prefetch defines its sample group: identical input and output byte sizes,
hop count and rounds per segment. Keep that group's data and workload
mix comparable across windows. Other groups, ordinary `cpu::dispatch`,
affine kernels, and administrative work retain their original settings.
Every managed probe still uses the checked kernel bindings and the
fabric's existing placement, capacity, aging and admission predicates.
The operation-local demand variant uses the same work units and reports
zero speculative requests, retaining the original demand charges. A
variant is fixed for the node once published, including across segments.

The I/O owner evaluates fixed, half-open windows in both agent modes. A
sample must be published to the CPU, finish execution, and be consumed by
the I/O owner in the same window and policy generation. Each window
retains the first 32 successful samples. A sample separates the sum of
segment execution intervals from the longest segment CPU queue wait in
that node. The policy compares the upper median of each distribution. If
there are too few samples, both medians are unavailable. When two or more
windows elapse without evaluation, the owner discards stale evidence,
counts the elapsed windows and breaks the confirmation streak. A probe
that completes while the I/O owner is paused does not become fresh
evidence when the owner resumes.

The deadline miss rate covers accepted `try_submit` flows with explicit
deadlines on useful FILE stages. At flow handoff, an offer contributes
once if all its dated stages succeeded before their deadlines or if any
of those stages missed. A stage misses if its terminal outcome reports a
deadline stop or if it succeeds at or after its deadline as observed at
node terminal. If there is no known miss, an unrelated failure,
cancellation or skip of a dated stage censors the offer. An unfinished
offer does not enter the denominator; its age is guarded separately.
Undated work, rejected offers, timer schedules and `transform_file`
are outside this rate. They still keep their own existing accounting.
Read `deadline_misses` and `deadline_eligible` on the closed-window status
to compute the rate. A zero denominator means unavailable, including for
windows crossed during an owner pause. Deadline outcomes belong to the
window containing the receiver handoff timestamp. Delivery latency and
the `receiver_delivered` trace event use that same timestamp. Losing a
trace event does not change deadline attribution.

1. Record the first sufficient service window as the observation reference.
   Consider a demand-only trial after two consecutive sufficient windows
   whose service medians exceed the reference by at least
   `service_regression`, and after the dwell. Queue growth alone cannot
   start a trial.
2. Compare demand-only to the last window before the switch. Starting at
   the dwell boundary, continue using demand-only only if service improves
   by at least `service_improvement`, median CPU queue and unfinished-offer
   age have not grown by `queue_growth` or more, and neither runtime offer
   rejections nor deadline expirations have increased. A fresh deadline
   miss rate above the trial-entry window's rate triggers rollback with
   `deadline_rate_increased`. A fresh miss without a comparable
   trial-entry denominator rolls back with
   `deadline_miss_without_reference`. A window with no eligible
   outcomes does not establish an improved rate. The existing expiry
   and rejection guards also protect work outside this rate; an external
   producer must still track externally scheduled or unsubmitted offers.
3. Roll back to the registered variant on a guard failure or at the first
   evaluated boundary at or after `trial_limit` without enough fresh
   samples. After rollback, a new
   trial requires recovery to within half the service-regression threshold
   of the initial reference, two new high windows, and another dwell.
   After an accepted trial, later windows still apply the rollback guards.
   Shutdown stops new decisions and drains or cancels already accepted work
   under the existing runtime contract.

`runtime_metrics::prefetch` contains a bounded, nonblocking snapshot of
the current variant, trial state, change count, last change reason, window
count and last decision, sample count, separate medians and deadline
miss/eligible counts. It is empty when
disabled or if publication overlaps the copy. Variant changes also emit
an I/O-lane `prefetch_changed` event with the full status, subject to the
ordinary trace loss accounting. An absent hardware counter stays unknown;
this controller uses measured service and observed offer outcomes and makes
no pressure estimate from modeled traffic or missing counters. The
controller uses fixed caller backing and does not allocate or call outside
the runtime to take decisions. It adds no new blocking path. Snapshot and
trace lifetime and synchronization rules are the same as for other runtime
observations.

These are control-window signals. Claims about a workload or platform
require the paired independent evaluation and data-quality gates in
[benchmarks/README.md](../../benchmarks/README.md).

## Owned file → VES → file convenience sender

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

An external coordinator can wait on `when_quiescent()` with its own deadline
and call `runtime::shutdown_status()` if that deadline expires. The query
returns a `runtime_shutdown_status` value. It is nonthrowing, does not allocate
or wait, and does not drive, cancel, close, or join anything. It is safe on
non-owner threads, including while a callback or native release holds a lane.
Keep the runtime and its caller-provided storage alive for the call;
serialize observation with owner destruction. The coordinator must keep the
owner and storage in place after a timeout so the lanes can finish and the
normal join can run.

- `requested` means the root gate recorded a shutdown request. Before a
  request, the query returns empty diagnostics.
- `execution_quiescent` reports the same publication that makes
  `when_quiescent()` eligible to deliver value. It can be true before
  management receivers return or agents join. It says nothing about arena
  reclamation. When true, the returned obligation fields are clear.
- `root_publications_pending` samples pre-seal holders of the root gate.
  `managed_slot_occupied` includes managed admission, accepted FLOW work,
  cleanup and the completion callback tail.
- `cpu_work_pending` samples occupied CPU work slots and deliveries,
  including callbacks running on the CPU. An empty optional means the
  ledger sample was unavailable. `callback_retirement_pending` samples
  queued or running native callback destruction; the retirement
  acknowledgement may still be pending after destruction.
- `last_io_obligation` is the I/O owner's last reported
  `runtime_io_shutdown_obligation`:

  | Value | Meaning |
  |---|---|
  | `application_callback` | The I/O owner entered an application control task or a receiver for a managed flow, file transform, or scheduled I/O. |
  | `scheduled_io` | A scheduled I/O delivery remained when the owner checked whether it could seal execution. |
  | `arena_returns`, `notifier_publishers` | In-flight online arena returns or runtime notifier users delayed teardown. |
  | `ring_close` | The owner entered a ring close attempt whose result has not been reported. |
  | `ring_commands`, `ring_service`, `ring_publishers`, `ring_native` | The ring close attempt reported pending commands, service, ring publishers, or native retirement respectively. Native retirement includes final wake/cancel events and registration shutdown. |
  | `lane_retirement` | The owner found the CPU or callback retirement lane still needed to retire. |
  | `none` | No I/O checkpoint identified an obligation. |

These are independent observations. A checkpoint can lag progress, and
the fields do not enumerate every request or form a cross-lane snapshot.
Clear obligation fields alone are insufficient to establish quiescence,
including before the caller-driven owner has run any shutdown turns.

Output leases can survive runtime join and destruction. Their subsequent
release is offline and cannot access an I/O agent or recycled notifier.
The independent reclamation domain reclaims eligible arenas on its
explicit maintenance path. Account and lease backing remain caller-owned.

### Worker memory maintenance

`runtime_config::worker_resources` is empty by default. For runtime-owned
CPU lanes, supply one distinct, non-null, prepared `worker_resource` per
lane, in lane order. Requirements and startup reject invalid counts, duplicate
resources, and caller-driven mode. Startup fails if a resource is already
bound or unavailable. The runtime retains shared ownership, binds each resource
on its CPU thread, performs bounded maintenance outside scheduler locks, and
retires it on that thread before reporting the lane stopped. The caller must
keep allocations and adapters alive under the worker resource lifetime rules;
retirement does not invalidate externally held resource objects. Setup may
allocate and block; maintenance is bounded by positive block and slab quotas
and a soft time budget. Do not modify the supplied span during setup.
