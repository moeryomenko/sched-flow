# Private Linux ring owner

This is the private owner, mailbox, and native retirement implementation from
frozen design §§23, 24 and 29.
Build it against an explicitly selected, already installed liburing:

```shell
cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15
cmake --build --preset gcc
ctest --preset gcc -R 'sched-flow.uring-' -V
```

The default portable build does not look for liburing or install
the optional `sched_flow::linux_uring` target. Its supported consumer
interface is documented in the [FILE reference](../../../docs/api/files.md).
The installed feature manifest lists the liburing dependency and provider
options. The [lab inventory](../../../docs/platforms/lab-inventory.md)
records the tested tuples, observations, and remaining qualification work.
On the provisioned A3 host, run the named ring, relocated FILE and NET
consumers, and both installed STATIC modes together:

```shell
cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15 \
  -DSCHED_FLOW_TEST_NAMED_URING=ON
cmake --build --preset gcc --parallel 2
CMAKE_BUILD_PARALLEL_LEVEL=2 ctest --preset gcc -j1 -L '^named-uring$' -V
```

## Start and tear down

Construct, start, drive and close each ring on one thread. Keep that
thread and the object alive until all remote callers have returned.
`start()` checks capabilities. The overload taking a pin compares its two
strings with the running kernel's release and build. Both require the
liburing header and linked runtime versions to match the CMake pin.
`start_development_probe()` explicitly marks its report as development
and can request experimental modes. Startup does not attempt a fallback.
A successful report includes observed
kernel identity, liburing
version, effective setup and feature bits returned by liburing, and the
mandatory opcode results. The [FILE polling API](../../../docs/api/files.md#polling-profiles)
selects optional profiles explicitly; their private setup lives in `poll/`.

Startup opens a nonblocking, close-on-exec eventfd and creates a private
`SINGLE_ISSUER | DEFER_TASKRUN | R_DISABLED` ring. It checks `NODROP`,
`EXT_ARG` (for timeout waits without a timeout SQE), and the mandatory file,
network, poll and cancellation opcodes before enabling and arming the wake
poll. A failed stage returns a typed error and releases partial resources
before exposing the notifier. Setup and opcode probing may allocate or
enter the kernel. A successful instance must close explicitly.

Seal command publication, service all accepted commands, and quiesce the
external control and work lanes before closing. `try_close` checks for
accepted commands and attached native resources, then seals notifier acquisition
and returns pending until all previously accepted publisher guards retire. It
then cancels any live wake
poll and drains both corresponding CQEs before destroying the ring and
closing the eventfd. Run non-parking owner turns for `commands_pending` and
`service_pending`; initiate resource cleanup before waiting for teardown.
retry `try_close` for pending publisher guards or native events. Post-seal
commands stay with their producer. When notifier acquisition has sealed, a
caller uses its offline path. An unexpected notifier, enter or CQ identity
error emits a bounded diagnostic and terminates rather than guessing at
retirement.

## Work and parking

Each producer supplies a unique, initialized command record. The atomic
publication point prepends it; the owner incrementally reverses a detached
batch and consumes it before taking a newer batch. A reservation without a
publication does not block adoption of other records. A successful caller
must stop accessing the command at publication. The owner copies its
callback fields and releases its mailbox credit before adoption; the
callback may retire the command. The independent notifier guard remains
held through the signal syscall. The CAS loops do not promise wait-free
initiation.

Remote publishers first publish the command or reserved control state, then
mark the park predicate and write the eventfd. `EINTR` retries; write
`EAGAIN` means a pending signal. The one-shot poll is drained and rearmed
before the final recheck. The owner acquires and clears the marker before
draining and again before parking: a signal racing with the drain either
leaves observable work or forces another turn. A write after the recheck
is retained by the active poll/eventfd. The marker never suppresses a write.

Each turn gives the control, commands, CQ, deadlines, returns, admission
and delivery phases configured positive budgets. Reversing one command
link counts as one unit. Submit and nonblocking `GETEVENTS` each have one
dedicated phase; deferred kernel work gets service even when every userspace
phase is full. CQ fields are copied before advancing, then checked against
live internal identities. The idle wait requests one CQE or the nearest
deadline supplied by `owner_work`. A timeout, wake, or retryable interruption
returns control to the caller. The phase hooks are internal, bounded,
nonthrowing and non-reentrant. Reserved control paths do not consume
ordinary mailbox space.

## Native admission and retirement

Construct a `device_group` over the participating ports, bind one
`native_service` per port on its owner thread before startup, and attach
descriptors after successful startup. Participants and the ring outlive
services, remote publisher calls and control notification tails.

The private native path supports finite positional transfers and
numeric/direct close. The [FILE provider](../../../docs/api/files.md)
configures regular-file range ordering and exact/all suffix admission.
An intermediate suffix releases native credits only once its target and
any cancellation retire; the logical record, payload and range stay live.
Service-family callers validate descriptor capabilities and flags before
attachment and retain stable resource controls through remote calls and
attached operation/waiter lifetimes. Ordinary sockets use the
[NET service](../../../docs/api/net.md) on the same ring.

- Posting uses separate accounts for commands, logical operations, retained
  payloads, timers, stop callback records and terminal delivery. A rejected
  post has no native effect. Native requests and SQ space are counted
  separately; activity cannot consume the wake-poll SQ reservation.
- Device operation and byte credits are one atomic transaction across
  participating shards. A loser retains its logical and payload lifetime
  accounts and retries after a release notification. Weighted round-robin
  chooses between classes, with bounded priority values and FIFO ties.
  A nonzero resource ordering key prevents younger requests with that key
  from passing. Once a request reaches the configured bypass count, it can
  claim a group release turn with no partial active permits. Finite work and
  control continue while conflicting younger traffic waits.
- SQE commitment and shared-head consumption are separate. A short enter or
  retryable error preserves the unconsumed suffix; the owner never prepares
  it again. With SQPOLL, publish is the liburing release-flush boundary; the
  syscall result is not a consumption count, and a CQE can precede the
  kernel's shared-head update. The SQ still uses the shared head for space
  and teardown checks. Startup checks that the effective CQ can hold the
  configured target/cancel, close and wake burst. CQ pressure pauses useful SQE
  admission while CQ draining and `GETEVENTS` continue. A dropped entry or
  impossible event is fatal.
- The target, its optional cancel, and a descriptor close have distinct
  identities. Stop is recorded and wakes the owner without a command;
  callback removal uses the reserved callback retirement service before
  terminal delivery. The acknowledgement's readiness transition is the
  retirement lane's last use of the transfer; its subsequent notification
  uses the independently-lived port. A committed target is submitted even if
  stop arrives before enter. Neither cancel success nor `ENOENT`/`EALREADY`
  is a target result. The request keeps its native credit, record and buffer until both
  required CQEs retire. A valid target success wins over postcommit stop.
  An incomplete committed result carries `io_error`; a precommit external
  stop delivers stopped and a precommit deadline reports no effect.
- Attachment reserves a cleanup record. Close connection reserves an
  independent management waiter and delivery slot; `start` seals useful
  acceptance and never looks for another ordinary slot. Started waiters
  join one cleanup. The owner waits for accepted operations to release the
  resource before issuing close. A retired control can resolve a reserved
  waiter inline even after ring shutdown. Last-handle cleanup can signal the
  same embedded record without allocating a waiter.
- Direct close uses the direct helper without `IOSQE_FIXED_FILE`. An ordinary
  close error never retries the numeric descriptor. An uncertain canceled
  close (or a failed direct close that does not prove the slot absent)
  leaves the descriptor claim in the resource control for reconciliation.
  `take_recovery` transfers this claim; it does not authorize a retry of a
  possibly reused numeric descriptor. A close error does not imply
  successful reclamation.

`sched-flow.uring-retirement` injects short enters and both CQ orders through
the native service using the same submission ledger as the ring port.
`sched-flow.uring-native` uses a process-owned temporary file and forces a
short enter through the real development ring. It verifies readback and
joined close without certifying a host for the pinned profile.
`sched-flow.files-native` exercises positional and direct transfers with
process-owned temporary files. Its `pinned RELEASE BUILD` invocation
requires the test filesystem to report `STATX_DIOALIGN` for a regular file.

## Fixed registrations

The [installed FILE API](../../../docs/api/files.md#fixed-registrations)
selects fixed files and buffers explicitly after checking the running
system. A3 is the named qualification fixture. In addition
to the native, client, and wake burst, startup reserves CQ capacity for
one pending release per table slot. Resource tags use their own identity
family, disjoint from wake, file and socket requests. Old backing and
descriptor controls remain retained through the corresponding release CQE.
The owner verifies the tag's slot, generation, result and flags before
releasing it.

`sched-flow.uring-fixed-named` exercises real registrations, fixed SQEs,
replacement and teardown on the exact tuple. The installed consumer runs
`consumer.linux-fixed-named` from a relocated prefix. Deterministic
retirement tests inject delayed tags, failed replacements and cancellation
ordering; those cases complement native observations.

`sched-flow.uring-clone-named` and relocated `consumer.linux-clone-named`
exercise native whole-table cloning of a sparse FIXED source, fixed reads
and writes on both rings, and both destruction orders. The clone has no
resource tags of its own. Its backing leases retire after service quiescence
and successful synchronous unregistration. The retirement model separately
injects clone failures, interrupted unregistration and delayed source tags.
The source and clone share one owner-driven access ledger with entries
embedded in the bounded native request records. Conflicting fixed ranges
return a busy error before SQE commitment and retire their claims at
application delivery. The consumer counts fixed SQEs while each owner is
polled independently.

## Device commands (§28.2)

The private `device/commands.hpp` lane defaults to disabled. Explicit
`exclusive_block_target::open(path)` opens only the caller-selected block
node with a Linux exclusive claim. The caller must validate the opened
target and coordinate access to it before granting a command and byte range.
`ring_owner::start_device` takes that handle, a grant naming the resource
generation, and an optional kernel pin. It retains a close-on-exec duplicate
of the same open file description, with no second open by device path.
Ordinary startup does not look for block devices.

Startup reserves one extra CQ entry, checks `IORING_OP_URING_CMD`, and
requires a writable whole block device with a matching sysfs disk
sequence, known size, sector and discard alignment, and a nonzero discard
limit. Only `BLOCK_URING_CMD_DISCARD` is available. Requests must stay
within the grant and fit the block queue's alignment and size limits.
There is no generic ioctl or raw command interface.

The owner polls one event at a time. A committed request retains its slot
and exact byte charge until the provider reports both a correlated terminal
result and actual access release. Neither event alone permits delivery,
reuse or teardown. A provider may refuse before commitment with no effect;
a committed error preserves the reported effect certainty without retry or
fallback.

The selected one-shot block command ends access at the correlated
zero-flag terminal CQE. The provider reports the terminal result and
access release separately to the lane. The owner cannot close with an
active request. A negative CQE is an error with unknown effects; it is
never retried through another backend.

The recording-provider test checks authorization and accounting in
userspace. The [DEVICE guest runner](../../../tests/io/iopoll-vm/README.md#device-a4)
checks the live authorization, release sequence, and effects on disposable
virtual media. Keep the fixture unmounted, with no competing I/O in the
authorized range during the command.

## Optional profile probes

`sched-flow.uring-poll-config` checks invalid options and incorrect pins
without opening a ring. With `SCHED_FLOW_TEST_NAMED_URING=ON`, the normal
and SQPOLL cases run against the exact named release/build. Invoke
`sched-flow-files-test` separately with
`poll-normal`, `poll-sqpoll`, or `poll-iopoll`, and with no suffix, `-batch`,
`-workers`, or `-batch-workers`, followed by `RELEASE BUILD` for a named
run. Each invocation uses a fresh process and
checks the selected settings, FILE transfers, a durability fence, stop and
cleanup. The [IOPOLL VM runner](../../../tests/io/iopoll-vm/README.md)
exercises the four named IOPOLL profiles on the A4 guest scratch filesystem.
Failed requirements produce a nonzero exit. The single remote
sync offer-to-delivery sample includes producer scheduling, control-ring wake
and filesystem synchronization. It is a functional diagnostic rather than an
estimate of batching cost or a release benchmark capture.

### Separate FILE minimum-wait issuer

The development minimum-wait probe waits for a count on the entire
control CQ. The eventfd poll contributes one ordinary CQE, in the same CQ
as FILE results. Linux's minimum-timeout wait cannot distinguish that
CQE from a FILE result: a notification arriving during the minimum
window can leave the owner waiting for more CQEs or for the window to
expire. This applies to both mailbox publication and stop notifications.
Checking the eventfd or publication marker before parking closes the
lost-wake race; it cannot change the exit condition of a wait already in
progress. The timeout check for a near deadline does not cover a control
publication that happens after entering the kernel.

A first-CQE wait can adopt that single notification. It can still drain
multiple ready CQEs up to the owner turn's existing CQ budget. That is
opportunistic draining, not native minimum-wait coalescing. A native
minimum wait can intentionally collect a batch only where postponing
every CQE in its first window is acceptable. The shared control ring
does not provide this isolation, and the IOPOLL storage ring does not
use the control-ring minimum wait.

The explicit FILE `separate_batch_issuer` profile uses a second
SINGLE_ISSUER / DEFER_TASKRUN ring on one library-owned thread. The
caller continues to drive the first-CQE control ring, all logical
adoption and arbitration, and receiver delivery. Only the helper
submits or reaps FILE SQEs, including close, sync and async cancel.
Every native completion is forwarded once to the existing native
service; stop and close retain the existing target, cancel and buffer
barriers. Neither bridge allocates during progress. The helper publishes
the consumed kernel SQ prefix separately from CQ events so cancellation
can address a native target before its completion arrives. The caller
registers the earliest stopped target waiting for that prefix and rechecks
before parking. Only an advance that reaches the registered ticket can wake
the caller for an acknowledgment. Forwarded completions can wake it
independently, as can external stop and command publications.
Committing to the bridge is irrevocable, like reserving a caller-owned
SQE before submission: the caller keeps the request's native record and
payload, and the helper still has to publish the SQE to the kernel.

The caller can grant a single native batch from a completed park
check. Command and stop notifications revoke that grant. Moving to a
new caller turn invalidates the old grant; a caller turn begun during
an active batch cannot bank a second one. The data issuer handles the
bridged requests before checking for another grant and cannot batch
with outstanding native management. The bridge eventfd remains armed
for one-CQE progress; its CQE may join a batch when a new native
request arrives during the wait. The minimum window is not a hard
dispatch bound. When stopping, the caller seals publication and drains
native obligations before the helper retires its own wake poll and
joins. No application callback or registration moves to the helper.
The explicit shared wait runs on the control ring and can delay control
notifications by the batch window.
