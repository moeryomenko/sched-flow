# Signal-safe try scheduling

The optional `try_schedule` package component exposes
`<sched-flow/try_schedule.hpp>` through `sched_flow::try_schedule`. Request it
with `find_package(sched-flow CONFIG REQUIRED COMPONENTS try_schedule)`.
The installed feature manifest reports `TRY-SCHEDULE` and
`linux_x86_64_signal_slot` only when the component is enabled.

## Scheduling and completion

Use the following types and functions from `sched_flow::execution`:

| API | Contract |
|---|---|
| `try_scheduler_t`, `try_scheduler<S>` | Marker and concept for schedulers that additionally provide a try sender. The concept can check the interface; it cannot certify third-party implementations or receiver code. |
| `try_schedule(scheduler)` | Calls the scheduler's `try_schedule()` member. The result is a sender whose `set_value` completion scheduler must equal the input scheduler. Construct the sender outside the handler. |
| `would_block_t` | Terminal capacity error delivered through `set_error`. |
| `signal_schedule_slot` | Caller-owned, immovable one-credit context. A new slot has one credit. `get_scheduler()` returns a copyable, non-owning `signal_scheduler`; schedulers for the same slot compare equal. |
| `signal_schedule_slot::rearm()` | Restores one credit. Call outside the handler after consuming the previous notification. Rearming is not a counter and does not let credits accumulate. |
| `signal_schedule_receiver(result)` | Borrows a `std::atomic<signal_schedule_result>`. It has an empty environment (`never_stop_token`) and no callback. Its two terminal member calls publish `value` or `would_block` with a release store. Initialize the result to `pending` before handing off the connected state. |
| `signal_scheduler::schedule()` | Ordinary inline sender for the same receiver. It always completes with `set_value()` and does not use a credit. |

`connect(try_schedule(scheduler), signal_schedule_receiver{result})` produces
an immovable operation. Its `start` returns `void` and makes exactly one
attempt to consume the credit. If accepted, it calls `set_value()` immediately
on the starting thread; if full, it immediately calls `set_error(would_block_t{})`.
There is no queued or deferred work. Read the result with an acquire load.
A capacity error leaves the credit unavailable; retry with a different
connected operation. An operation is started at most once.

## Thread and signal requirements

Only initiation of the exact connected try operation is covered. Its complete
path performs one lock-free byte exchange and one release byte store; it
does not allocate, lock, wait, register or retire callbacks, or call the
standard library out of line. It invokes only the selected receiver's
completion, which stores the result. Other receivers, including lookalikes
with `noexcept` completion or receivers with a stoppable environment, cannot
connect to this try sender.

Prepare, connect, and publish the state outside the handler. Use a
signal-safe handoff (the fixture uses a lock-free atomic pointer) and keep
the slot, connected operation, and its result alive and stationary until
the handler returns and cannot access them again. Result publication alone
is not permission to end those lifetimes while the handler may still use
them. Do not start the same operation from another thread or nested handler.
Distinct operations can contend for a live slot; they need distinct result
storage and at most one takes the credit between rearms. Serialize rearming
with the owner consuming the prior accepted notification. No scheduling or
wall-clock latency bound is promised.

The application is responsible for a signal-safe handler and safe code
generation at the call site. Use direct linkage into an executable and
verify that the handoff and call to `start` introduce no instrumentation,
lazy binding, or unsafe helper calls. Install, configure, rearm, and tear
down outside the handler.

## Tested configuration

Opt in with `-DSCHED_FLOW_ENABLE_TRY_SCHEDULE=ON` using the single-config
Release presets on native Linux x86-64 (SysV LP64). The selected toolchains
are GCC 16.2.1 or Clang 23.1.5, libstdc++ 16 (`__GLIBCXX__=20260810`),
and glibc 2.44. The lab run used Arch Linux and GNU `objdump` 2.47. The
static provider's exact `start` body is checked before archiving; code
generation that differs from either audited sequence fails the build.
Build before installing, including after reconfiguring an existing build
tree. The opt-in package accepts only a Release install. A failed audit
invalidates the build-tree feature manifest; correct the build flags and
rebuild before trying the install again. Use a fresh install prefix when
changing the option so files from a previous install cannot carry over.

The native `SIGUSR1` fixture checks immediate value, full-slot error, and
recovery after rearming, through both the build tree and a relocated
install. Its linked handler and provider are also disassembled. The
provider is disabled by default; the default install omits the header,
target, and capability. This validation is specific to the provider, token,
receiver, and build above.
