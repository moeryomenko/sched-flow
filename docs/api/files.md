# File transfers and synchronization

The installed Linux provider supplies `<sched-flow/linux_uring.hpp>` and
`<sched-flow/files.hpp>`. Enable it when building the package with
`-DSCHED_FLOW_BUILD_URING=ON` and set `SCHED_FLOW_LIBURING_VERSION` to the
exact installed liburing `major.minor`. The consumer's configuration
locates the same pin through pkg-config. Consumer C++ sources need only
sched-flow headers for the provider. The portable `sched_flow::io` target
provides value types and FILE error codes without liburing.

```cmake
find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring)
target_link_libraries(app PRIVATE sched_flow::linux_uring)
```

## Starting and driving the provider

`sched_flow::io::linux_uring::file_context::start(release, build)` takes
the exact `uname -r` and `uname -v` values from the deployment's provisioned
`LINUX-URING-7.3` configuration:

| Requirement | Exact value |
|---|---|
| Architecture | `x86_64` |
| `uname -r` | `7.3.6-arch1-2` |
| `uname -v` | `#1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000` |
| liburing | `2.15` |

It checks the provisioned strings and running kernel against this tuple,
the compile-time and linked liburing versions, and the required native
features and opcodes before returning a context. `start_development_probe()`
uses the package's exact liburing pin without imposing the named host tuple;
a successful probe is development evidence. No automatic
fallback is attempted. Startup errors return native errors in the generic
category when available, or `std::errc::operation_not_supported` for an
unsupported identity or capability. Startup may allocate and throw.

Start, move, use `adopt_file`, call `poll()`, and destroy the context on
the starting thread. Moving transfers ownership without moving that
thread's native state. `poll()` runs one bounded service turn without
parking for events. It may enter the kernel and deliver receivers; do not
reenter `poll()` or destroy the context from a receiver. Keep polling
until all started operations have completed. Release associated handles,
senders and operation states before destroying the context; its destructor
drains any resulting last-handle cleanup before retiring the ring. The
destructor may block on native retirement.

### Polling profiles

`file_context::start_polling(release, build, polling_options)` selects FILE
polling on the exact named A3 tuple. It accepts a normal ring or SQPOLL
with a requested 1 ms idle window, with the default one-CQE wait in either
case. Independently request bounded/unbounded io-wq ceilings `{2, 1}`.
On the same named tuple, explicitly request `separate_batch_issuer` with
`minimum_wait` to use the deferred-dispatch FILE batching mode (§28.6).
This mode is functionally probed and has no release performance claim.
The regular `start` and `start_development_probe()` entry points leave
optional polling and explicit worker limits disabled.

`start_polling_development_probe` allows experiments with other settings.
Its three-argument form first checks the same exact A3 tuple; its
one-argument form omits that kernel check. Minimum-wait and IOPOLL are
available through these probes. Minimum wait without `separate_batch_issuer`
is a shared-ring diagnostic accepted only through a development probe.
A4 verified IOPOLL functionality on
the documented QEMU NVMe guest; the kernel tuple alone cannot identify
a working filesystem and device.
These FILE contexts do not compose polling with fixed registration,
direct accept or NET profiles.

Options are requirements: an invalid combination returns `invalid_argument`;
an unsupported or denied native capability fails startup. There is no
silent retry with fewer options. Startup may allocate and throw.

| `polling_options` member | Requested behavior |
|---|---|
| `sqpoll_idle` | A positive millisecond count fitting Linux's unsigned field asks for a kernel submission thread. Zero leaves it off. This is the requested idle duration, subject to kernel tick rounding; it does not reserve a CPU. |
| `iopoll` | Adds a dedicated storage polling ring, with a normal companion ring. Only regular `O_DIRECT` descriptors with `STATX_DIOALIGN` may be adopted. It cannot be combined with SQPOLL. |
| `minimum_wait` | A zero count and delay leave one-completion waits in effect. For a separate issuer, specify two through eight CQEs and a positive delay up to 1 ms. Shared-ring diagnostics have their own CQ capacity limit. Requires liburing's minimum-timeout interface (2.8+) and kernel `IORING_FEAT_MIN_TIMEOUT`. |
| `workers` | Optional `io_worker_limits{bounded, unbounded}`; both counts must be between 1 and `INT_MAX`. The kernel may clamp them. The provider queries the effective maxima separately after applying the request. |
| `separate_batch_issuer` | Default `false`. Requires `minimum_wait`. Starts one library-owned FILE issuer thread, one additional normal ring and eventfd, and two fixed 64-entry bridges. Does not compose with SQPOLL, IOPOLL, explicit io-wq limits, fixed registration, or STATIC/caller-backed runtime modes. |

The shared-ring diagnostic can combine batching and worker limits as
described in the fixture matrix. `polling()` returns the active ring modes,
batch policy and the observed `control_workers` and `storage_workers`
ceilings, if configured. `batch_issuer_threads`, `batch_sq_entries`,
`batch_cq_entries`, and `batch_bridge_entries` report the provisioned
helper, its ring and each bridge; these counts are zero without the
separate mode. The helper is independent of io-wq. A missing worker
ceiling means none was verified by this context; it does not mean zero
workers. These are startup observations,
not per-ring worker reservations or a limit on total process threads. Use a
dedicated issuer thread when configuring io-wq limits: non-SQPOLL rings on
that thread can share the same kernel worker pool. A limit change may
persist in the issuer's kernel pool after context destruction, so retire
the dedicated issuer thread after the experiment. The separate FILE
helper inherits the starting thread's affinity and uses the platform's
thread stack defaults. The provider does not pin the caller or grant
elevated privileges. A moved-from context reports empty capabilities.

`wait_until(steady_clock_deadline)` drives one bounded owner turn and may
then park until a CQE, an interrupt, or the earlier of the supplied and
nearest operation deadlines. Call it again or call `poll()` to process
completions received during the wait. `poll()` does not park or grant a
new batch.
The shared-ring development diagnostic can delay a control notification
by its batch window. In the separate mode the caller's control ring
always waits for the first CQE. The caller adopts commands, stop intent
and deadlines in its ordinary bounded turns, independently of the
helper's wait. Only the helper touches the data ring. It may use a native
minimum wait after a caller park check when enough transfers are active
and the nearest relevant deadline is farther away than the configured
delay. A pending stop or native management request blocks another batch
wait; if a batch wait is already in progress, native cancellation can be
deferred to the helper's next turn. A bridge notification racing that
wait also occupies one kernel CQE. The configured delay is not a
wall-clock bound on wake, dispatch or target retirement.

The helper never calls application receivers. The caller must keep
driving `poll()` or `wait_until()` and retain buffers and operation states
through their existing completion barriers. Close still drains the
target, outstanding cancellation and resource obligations, then closes
the descriptor. Destroying the context after the usual owner-thread
cleanup retires the helper's notifier and joins the helper; it may
block. No helper is provisioned by defaults or a probe that did not
request it. Both owner entry points can enter the kernel and deliver
receivers on the owner thread; the same lifetime and reentrancy rules
apply.

With IOPOLL, positional transfers use the storage ring. Durability fences,
close, wakeups and stop arbitration use the companion service. A committed
storage request drains to its own target completion. The selected storage
profile does not submit `ASYNC_CANCEL`; a companion-ring cancel cannot name
its requests. Stop or shutdown prevents further suffix commitment but
cannot promise to abort a device operation; the owner keeps driving both
rings and retains the payload until retirement. A full success already
committed can still win the race. Storage-ring setup does not establish
device/filesystem support; an error from a committed transfer retains its
normal effect information and is never replayed on the companion.

See the [lab inventory](../platforms/lab-inventory.md#polling-profile-qualification)
for the required fixtures and measurements.

## Handles and operations

`file_handle` is move-only. A default-constructed or moved-from handle is
empty. Its Boolean conversion tests whether it names a control; it does not
test whether that control is still open. Acquire the handle with
`context.adopt_file(fd)`. It validates a consumer-owned regular file
descriptor and rejects writable append descriptors. Success transfers
exclusive descriptor ownership; on error or exception the caller still owns
it. Do not close the descriptor or change its file status flags after
successful adoption. Adoption may allocate, block in a syscall or throw
on allocation failure. Errors are `io_error` with operation kind `open`.

All senders are lazy. Connect an rvalue sender to obtain an immovable
operation state. Factories neither allocate nor perform I/O; `connect` may
allocate operation state or throw while storing the receiver. `start` is
nonthrowing and does not wait for capacity or I/O. It may immediately
deliver `io_error` for a closed or empty handle, unsupported access, an
invalid lease, or exhausted publication capacity. An accepted transfer's
value is delivered on the owning I/O agent. The sender does not advertise an
unconditional completion scheduler.

| Factory | Value completion |
|---|---|
| `read_some_at(file, mutable_buffer, offset, options)` | `transfer_result` |
| `write_some_at(file, const_buffer, offset, options)` | `transfer_result` |
| `read_exactly_at(file, mutable_buffer, offset, options)` | `transfer_result` |
| `write_all_at(file, const_buffer, offset, options)` | `transfer_result` |
| `read_owned_at(file, buffer_lease, offset, options)` | `owned_read_result` |
| `sync_data(file, options)` | Empty success for file data and metadata needed to retrieve it |
| `sync_all(file, options)` | Empty success for file data and file metadata |
| `close(file)` | Empty success |

`file_options` carries an optional steady-clock deadline, an unsigned
within-class priority, and an ordering key (zero adds no key constraint).
`get_stop_token(get_env(receiver))` supplies the transfer's stop token;
the token must provide a callback constructible and destructible without
throwing. Precommit user stop can complete with `set_stopped`. An
interruption after a confirmed prefix reports `io_error` with the aggregate
count and reason. A fully successful committed transfer can complete
successfully despite a racing stop.

Borrowed buffers must remain live and free of conflicting access until
completion. An owning read consumes a writable lease, offers its authorized
span, and returns it in the result with a buffer-relative offset of zero.
Its read behavior is read-some. The lease is released on error or stopped
completion. A retained lease does not arbitrate conflicting payload access.
Keep the provider alive through handles, connected states, and initiation
calls. Operation states must remain alive through completion. Concurrent
factories may inspect the same handle; synchronize handle move, replacement
and destruction with any accesses to that handle.

`close` reserves its independent waiter during connection. Started close
seals new transfers, asks accepted operations to stop before the next
commitment, and joins the descriptor's existing cleanup. Committed target
and cancellation events retire before the descriptor closes. Success does
not imply durability. Close has no stopped channel; close on an already
retired handle may complete inline. Destroying or replacing the owning
handle requests the same cleanup without a waiter. The owner must continue
driving until cleanup finishes.

## Durability fences

`sync_data` uses the native data-only synchronization mode; `sync_all`
also requests synchronization of file metadata. Each fence covers earlier
writes on the same file control in owner acceptance order, including writes
that have not reached the kernel and all suffixes of a logical write. Later
writes cannot commit until the epoch is terminal. Reads can proceed where
range and ordering-key rules allow. Outstanding compatible waiters may
share one epoch; an intervening accepted write starts a new coverage interval.

An accepted write failure stays with the file control after the operation is
destroyed. A fence that covers failed writes returns the earliest such
failure with its original write identity, confirmed bytes, effect state and
stop reason. It issues no synchronization request. An accepted nonempty
write stopped before commitment counts as a canceled write; a positive short
`write_some_at` is successful. A subsequent write or synchronization does
not clear the sticky failure. Recovery requires application reconciliation
and a newly opened file control.

Stop requests and deadlines apply to each synchronization waiter. Precommit
user stop reports stopped; precommit deadline expiry reports `timed_out` with
no effect. If a waiter detaches after joining a committed synchronization,
it reports an error with zero confirmed bytes, the epoch identity and
unknown effects. A committed result can win a race with withdrawal.
Detaching one waiter does not cancel the underlying synchronization. Close
waits for committed synchronization to retire even if all waiters detach.

Transfer success does not imply synchronization. File synchronization does
not publish a durable directory entry. Creating or renaming an asset can
require a separate directory synchronization protocol. Closing a file does
not make it durable. Independent descriptor opens, aliases, mappings and
other processes require application coordination.

## Counts, ordering and direct I/O

- Offsets are explicit nonnegative byte positions. The range must fit the
  signed native offset limit; the current-position sentinel is rejected.
  An empty transfer succeeds on the owner without submitting a transfer
  after precommit arbitration. A positive short `some` result does not
  imply EOF. Zero from a nonempty read-some sets `end_of_stream`. Zero from
  a nonempty write reports `file_errc::no_progress`.
- `exactly` and `all` retain one logical identity until completion. Each
  suffix observes the native length limit and device capacity. An exact
  read that hits EOF reports `file_errc::unexpected_eof`. Incomplete errors
  include the confirmed prefix; failed native requests can report
  `effect_state::unknown` for effects beyond that prefix.
- The owner orders overlapping write/write and read/write ranges by
  acceptance order. It retains the full logical range through every
  suffix. Read/read or disjoint ranges may proceed concurrently, subject
  to native capacity and explicit equal ordering keys. This policy applies
  only to operations sharing a library file control. Independent opens,
  descriptor aliases, mapping access and other processes require
  application coordination.
- The file control uses one descriptor mode throughout its lifetime.
  Direct mode requires a usable `STATX_DIOALIGN` result. Every nonempty
  direct request validates the address, offset and length using the reported
  requirements. `file_errc::unaligned_direct_suffix` reports a confirmed
  short transfer whose remaining range cannot be sent directly. No
  buffered retry or read-modify-write is used. Even an aligned lease must
  cover the offered span. Do not fork with outstanding direct I/O to
  private mappings.

`make_error_code(file_errc)` maps the three FILE-specific conditions to
the `sched_flow.file` category without allocating. The category's
`message()` follows the standard library's string allocation behavior.

## Fixed registrations

The installed `sched-flow/linux_uring.hpp` exposes optional regular-file
profiles. Start a caller-driven `file_context` with the exact A3 kernel
release and build and a `fixed_registration_config`. A nonzero `files` or
`buffers` count requests that table; the two-argument `start` and the
development startup keep both off. Startup checks the exact linked liburing
version, the effective CQ capacity, resource-tag support, sparse table
registration, and (for buffers) both fixed transfer opcodes. Any failure
rejects startup before publication. Select a baseline context explicitly to
operate without the profiles. The installed manifest lists tested optional
profiles separately from the baseline's default-enabled set, which is empty.

On the owner thread between `poll()` calls, use `register_file(index, file)`
with a file adopted by that context. `update_file(token, replacement)` assigns
the slot to another adopted file; the old handle still owns its ordinary
descriptor. File positional transfers use the assigned slot until removal or
replacement. Durability fences use the original descriptor. `remove_file`
leaves the handle open. If installing a replacement fails after the old
registration was removed, the old token stays stale and the slot becomes
available after its release event. Close drains accepted operations, retires
the registration and closes the original descriptor. A release failure is
reported as a close error; the context retains the fixed claim for teardown.

Use `register_buffer(index, region)` with a nonempty writable memory lease.
`update_buffer(token, region)` replaces the registered region;
`remove_buffer(token)` removes it. `read_fixed_some_at` and
`write_fixed_some_at` accept an independent access lease and return the normal
`transfer_result`, `io_error` or stopped completion. The lease must come
from the registered unit generation and fit fully within the registered
region. A read into the buffer requires a writable access lease. The
application coordinates conflicting byte accesses through completion as for
ordinary borrowed transfers. Registration pins lifetime independently of
access and does not waive direct-I/O alignment. Fixed-buffer transfers use
the ordinary descriptor, independently of the fixed-file form.

File and buffer tokens are ring-local and generation-checked. Management
returns a `std::error_code` for unsupported, invalid, busy, stale, or native
errors. Poll until the previous release event before repeating an update
that returns busy. Buffer backing remains leased after update or removal
until the kernel's release event and remains valid through context teardown.
No transfer switches provider after native commitment.

### Whole-table buffer cloning

`file_context::start_cloned(source)` starts a new context and clones the
source's entire fixed-buffer table, including sparse holes, into the new
ring's initially unregistered table. Call it between polls on the source's
owner thread, in the same process. The source must have started with the
qualified A3 tuple and a nonzero fixed-buffer count. Startup rechecks the
tuple and fixed-I/O capabilities, then requires the native whole-table clone
operation to succeed under the kernel's shared address-space and accounting
checks. Startup can allocate and enter the kernel. Any failure leaves the
source usable and returns no destination; there is no fallback.

The destination has no fixed-file table. Its buffer snapshot is immutable
and has the same capacity and indices as the source. It holds its own lease
on each registered region. `destination.cloned_buffer(index)` obtains a
destination-local token; an out-of-range index returns `invalid_argument`,
a hole returns `no_such_file_or_directory`, and a context without a cloned
table returns `operation_not_supported`. Tokens cannot be used across rings.
The source can update or remove its own entries without changing the
snapshot. A source may have one live destination (`device_or_resource_busy`
while that claim is held), and a destination cannot be cloned again.

Either context can close first. Source leases follow tagged retirement;
destination leases survive until its native requests finish and the cloned
table unregisters. Fixed transfers on a paired source and destination
reserve their submitted byte ranges in a shared, bounded ledger. A file read
writes those bytes; a file write only reads them. Overlapping ranges may be
held together when both operations only read, and disjoint ranges may be
held independently. If admission finds an overlapping claim and either
operation writes the bytes, the new operation completes with `io_error`
(`device_or_resource_busy`, no effects, zero confirmed bytes, no native
request ID). It submits no SQE
and may be retried after the conflicting operation completes.

Each claim remains held until the provider is ready to deliver application
completion, including any cancel and callback retirement. The destination
continues enforcing this rule for its own fixed transfers if the source
closes first. Each transfer still requires its own access lease. The
application coordinates accesses outside this ledger, including direct byte
access, ordinary I/O, and I/O in unrelated contexts. Ordinary and
development startup do not clone.
