# TIME extension

Include `<sched-flow/ext/time.hpp>` and link `sched_flow::extensions`.
The declarations below are in `sched_flow::ext` and use the standard
Sched-Flow [sender/receiver protocol](execution.md). The installed feature
manifest identifies the timed providers and supported STATIC forms.

## Scheduling a timer

`monotonic_clock` names `std::chrono::steady_clock`. A deadline is a
`monotonic_clock::time_point` in the supplied provider's monotonic clock
domain. A [manual context](hosted.md#manual-execution-and-time) models a
separate clock with an explicit initial value and advances only on request.
Use that context's `now()` and advancement operations with its scheduler.
There is no wall-clock or implicit timer provider.

- `schedule_at(scheduler, deadline)` calls the scheduler's const
  `schedule_at(deadline)` member.
- `schedule_after(scheduler, delay)` calls the scheduler's const
  `schedule_after(delay)` member. `delay` is a `std::chrono::duration`.

The corresponding function-object types are `schedule_at_t` and
`schedule_after_t`. Each overload requires `execution::scheduler` and the
matching member to return a sender. It preserves that provider's sender,
attributes, completion signatures and exception behavior. A provider must
measure relative delay from operation start and route timer success onto the
supplied scheduler after unlinking its timer. Eligibility does not guarantee
a particular execution instant. A provider that uses Linux native timestamps
must convert explicitly to `CLOCK_MONOTONIC`; a C++ time point cannot be
reinterpreted as a native timestamp. This package supplies the manual timed
provider.

The manual provider accepts integral duration units exactly convertible to
native ticks. Overflow converting a positive duration or adding it to the
start time yields `set_error(execution::manual_timer_error::invalid_deadline)`
inline. Past absolute deadlines and nonpositive relative delays are ready
for the next drive. The manual timer otherwise sends `set_value()` or
`set_stopped()`. A stop request alone does not move a future manual timer
to the ready queue; advance the clock and drive the context to drain it.
Manual handles and connected operations borrow their context. The caller
supplies typed operation storage and keeps the context alive until all use
has retired. No scheduler lock is held during terminal delivery.

## Racing children

`when_any(children...)` (`when_any_t`) requires at least one sender. The
expression owns decayed sender captures. `connect` connects every child
before `start` can publish anything. If downstream stop wins before start
authorization, no child starts. After authorization, every child starts once
in argument order. An inline winner requests internal stop, and later
children observe that same token. Other forwarded queries come from the
downstream environment.

Completion signatures are computed from each child's actual environment:

- Child `I`'s `set_value(args...)` becomes
  `set_value(indexed_result<I, std::tuple<std::decay_t<Args>...>>)`.
- Child `I`'s `set_error(error)` becomes
  `set_error(indexed_result<I, std::decay_t<Error>>)`.
- A stopped winner or downstream stop becomes `set_stopped()`.
- If capturing a child result can throw, that child additionally declares
  `set_error(indexed_result<I, std::exception_ptr>)`.

`indexed_result<I, Payload>` is an aggregate with a compile-time, zero-based
`index` and an owned `payload` member. The selected payload is captured once,
then offered as an xvalue. Storing a pointer or a view does not extend its
referent's lifetime. Losing completions never replace the first terminal
outcome, even if a losing completion reports an error.

## Applying a timeout

`timeout_after(primary, scheduler, delay)` (`timeout_after_t`) owns decayed
copies or moves of the primary sender and the sender returned by
`schedule_after(scheduler, delay)`. It registers downstream stop and starts
the timer before authorizing primary start. If a winner is already fixed at
primary authorization, the primary stays unstarted. Otherwise it starts
once, with the internal stop token; another winner can request its stop.

The first terminal transition determines the result:

| Winner | Completion |
|---|---|
| Primary | Primary channel, with decayed, owned value or error payloads |
| Timer success (`set_value()`) | `set_error(timeout_error::expired)` |
| Timer provider error | Same error type after decay, with owned payload |
| Independent timer stop | `set_error(timeout_error::timer_unavailable)` |
| Downstream stop | `set_stopped()` |

`timeout_error` is the enum carrying the two timeout-specific error reasons.
Potentially throwing capture adds `set_error(std::exception_ptr)`; capture
failure preserves the winner and changes its result to that error. A timeout
does not undo a primary's effects or place a time bound on loser drain.

For both race algorithms, winner selection is synchronized. Child start,
payload capture, stop callbacks and terminal delivery run outside the
arbitration lock. Completion waits until all started children have reached
terminal and internal cancellation dispatch has returned. It runs on the agent
retiring the last outstanding obligation, possibly the `start` or stop
caller. There is no completion scheduler claim. Connect, capture and actual
child starts can invoke user code. No child is started during connection,
and starting a child can commit its effects even after cancellation is
requested.

The downstream token must support nonthrowing callback registration.
Deregistration can wait for an in-flight callback on another thread. Keep
borrowed stop sources alive through their registrations and through calls
to request stop. Keep the started parent facade alive until terminal delivery;
the receiver can destroy it then. Independent pins keep the connected states
and captured result alive during delivery. They can be destroyed on the
agent releasing the last pin, after the receiver returns. If a race is a
`with_resource` use child, release waits for destruction of the race
control and its children. An enclosing scope likewise holds its join until
the retained control has destroyed its children and captures. The same
rules apply to repetition.

## Repeating an operation

`repeat_n(factory, count)` (`repeat_n_t`) owns a decayed callable. The
connected operation invokes it as an lvalue to obtain a sender for each
iteration, including the first. Each child is connected to the downstream
forwarding environment and started once. The previous child's storage is
retired before constructing the next child. Inline success signals the
trampoline to continue after the child's `start` returns; it does not
recurse. Success payloads are discarded. After `count` successes, including
zero, the parent sends `set_value()`. It checks downstream stop before the
first child, between children and before final success. A pending child
observes the same downstream token and must complete before repetition can
end. Its error or stopped outcome is forwarded directly.

The signature set contains `set_value()`, `set_stopped()` and the child's
declared error signatures. If invoking the factory or connecting its result
can throw, the parent also declares `set_error(std::exception_ptr)` and
reports that failure from the trampoline. Completion runs on the start
caller or the completing child's agent. The factory can choose a resource
per child; repetition does not switch schedulers or supply any fallback.
User code controls effects at factory invocation and child start.

## Storage and exceptions

Factories can throw if a capture or timed provider member throws. Hosted
connection may throw for receiver/callable capture, child connection or
allocation. Each composite uses one shared control allocation at hosted
connection, plus allocations performed by connected children. The library
does not query an allocator for this control. Race results are stored directly
in the control. Repetition uses one in-place slot and performs no additional
control allocations per iteration; children can allocate according to their
own connection contracts.

The manual timers and nonthrowing composite forms support
[`try_prepare_static_connection`](static.md), including in builds with
exceptions disabled. Race connects, winner capture and operation setup must
be nonthrowing. STATIC repetition also requires a nonthrowing factory and
a nonthrowing child connection that needs no nested static reservation;
its fixed slot is reused for every iteration. Checked preparation reports
bad backing before starting work. No library heap fallback is used. Keep the
backing alive until the operation facade is reset and storage reports idle.
