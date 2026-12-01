# Private Linux ring owner

This is the owner, mailbox, and wake loop from frozen design §23.
Build it against an explicitly selected, already installed liburing:

```shell
cmake --preset gcc -DSCHED_FLOW_BUILD_URING=ON -DSCHED_FLOW_LIBURING_VERSION=2.15
cmake --build --preset gcc
ctest --preset gcc -R 'sched-flow.uring-' -V
```

`2.15` is the development host's version, not a certified Linux 6.12
pairing. The default portable build does not look for liburing or install
the private ring target. The feature manifest lists the build pin when
enabled, with an empty set of tested exact baseline tuples. The inventory
in `docs/platforms/lab-inventory.md` describes the remaining lab requirements.
On an exact provisioned host, the native test executable accepts
`pinned RELEASE BUILD` to exercise the same cases through `start`.

## Start and tear down

Construct, start, drive and close each ring on one thread. Keep that
thread and the object alive until all remote callers have returned.
`start` requires Linux 6.12 and exact `uname` release and build values from
the caller's provisioned configuration. Both startup paths require the
liburing header and linked runtime versions to match the CMake pin. The
explicit `start_development_probe` path omits only the kernel identity
restriction and marks its report as development. Neither path attempts a
fallback. A successful report includes observed kernel identity, liburing
version, effective setup and feature bits returned by liburing, and the
mandatory opcode results; no optional profiles are enabled.

Startup opens a nonblocking, close-on-exec eventfd and creates a private
`SINGLE_ISSUER | DEFER_TASKRUN | R_DISABLED` ring. It checks `NODROP`,
`EXT_ARG` (for timeout waits without a timeout SQE), and the mandatory file,
network, poll and cancellation opcodes before enabling and arming the wake
poll. A failed stage returns a typed error and releases partial resources
before exposing the notifier. Setup and opcode probing may allocate or
enter the kernel. A successful instance must close explicitly.

Seal command publication, service all accepted commands, and quiesce the
external control and work lanes before closing. `try_close` checks for
accepted commands, seals notifier acquisition and returns pending until all
previously accepted publisher guards retire. It then cancels any live wake
poll and drains both corresponding CQEs before destroying the ring and
closing the eventfd. Run non-parking owner turns for `commands_pending`;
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

The current native event set is the wake poll and its cancellation. Opcode
availability is not operation support. File/socket operations, registration
tables, and their native lifetimes belong to later service-family nodes.
