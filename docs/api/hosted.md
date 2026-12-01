# Caller-driven execution resources

Include `<sched-flow/hosted.hpp>` and link `sched_flow::core`. All declarations
are in `sched_flow::execution` and use the [execution protocol](execution.md).
The installed manifest lists these facilities under `partial_modules.HOSTED`.
See the [buildable example](../../examples/hosted.cpp).

## Scheduling and lifetime

- `inline_scheduler{}` is a stateless handle. All instances compare equal.
  `schedule()` yields a sender with `set_value_t()`. Its `start` calls
  `set_value()` on the calling thread, even if stop has already been
  requested.
- `manual_execution_context::get_scheduler()` yields a handle to the
  manual context. `schedule()` yields `set_value_t()` or `set_stopped_t()`.
  Accepted work completes on a thread driving the context. Work submitted
  after manual `finish()` completes stopped on the submitting thread.
- `run_loop::get_scheduler()` yields the R10 handle. `schedule()` declares
  `set_value_t()`, `set_error_t(std::exception_ptr)` and `set_stopped_t()`.
  The exception signature preserves the R10 contract. On this portable
  implementation queue publication is nonthrowing and does not emit that
  channel. Construction of the receiver capture may throw from `connect`
  before work starts.
- `run_loop::get_static_scheduler()` uses the same queue and driver with
  just `set_value_t()` and `set_stopped_t()`. This is the exceptions-disabled
  form.

All handles model `scheduler`. Copy, swap, equality and destruction are
nonthrowing and acquire no resources. Handles of the same type from different
contexts compare unequal. Handles and senders borrow their context. The caller
keeps it alive through all use of those objects and their connected operations.
The value-completion scheduler query returns the originating handle for each
sender. Run-loop senders also provide that query for stopped; manual senders
do not because submission can be rejected inline. Each resource has the R10
default weakly-parallel progress guarantee.

Inline, manual and STATIC run-loop connections require nonthrowing receiver
capture for the actual argument category and use the caller's final operation
storage directly. Start each immovable operation once and keep it alive to the
beginning of its terminal invocation. The receiver can destroy it then. Queue
and timer links are detached first, and both environment queries and completion
run without a scheduler lock. Manual and run-loop work checks
`get_stop_token(get_env(receiver))` when driven. It samples the token as a
const lvalue and destroys any query temporaries before terminal delivery.
The observed stop request completes stopped; a later request cannot replace
the selected completion.

Contexts and operations are fixed-size typed storage (`sizeof` and `alignof`
of the concrete type). Queue links and timer records live in the operations;
control records live in the contexts. No dynamic backing is required, and the
library creates no execution agents and has no allocator fallback. User
callbacks and captures control their own resources. Contended synchronization
can park the calling thread; the scheduling operations are not wait-free.

## Manual execution and time

`manual_execution_context` starts with an empty queue and `now()` equal to
`time_point{}`. The aliases `clock`, `duration` and `time_point` use
`std::chrono::steady_clock` types. Their values here represent the context's
own clock; do not use wall-clock readings as manual deadlines. `advance_to`
takes a native `time_point`; `advance_by` takes a duration with an integral
representation and units exactly convertible to native ticks. These calls
return `false` for backward time or overflow and leave the context unchanged.
Successful advancement makes expired timers ready and invokes no receivers.

`get_scheduler().schedule_at(deadline)` takes a native `time_point`.
`get_scheduler().schedule_after(delay)` takes the same duration types as
`advance_by` and measures positive delay from `start()`. Past absolute
deadlines and nonpositive delays become ready immediately. If a positive
delay cannot be represented in native ticks or cannot be added to `now()`,
`start()` delivers `set_error_t(manual_timer_error)` inline, with the
enumerator `manual_timer_error::invalid_deadline`. These member hooks are
specific to the manual provider. Deadline validation precedes admission,
so `finish()` does not replace `invalid_deadline` with stopped. Stop is
sampled when the timer is driven; a stop request alone does not make an
unexpired timer ready.

`run_one()` executes at most one ready operation and returns whether it
executed one. `run_some(limit)` returns the number executed, at most `limit`;
zero executes nothing. `run_until_idle()` executes until no work is ready,
which may take indefinitely under continuous production. None advances time
or waits for work to become ready. Ready work is dequeued FIFO. Timers made
ready by the same advance enter the queue by deadline, in admission order for
equal deadlines. Submission of a future timer is linear in the number of
earlier timers; advancing is linear in the number made ready.

Submission, clock operations, `finish()` and driving synchronize access to
the context. Concurrent or reentrant drives can dequeue distinct work;
receivers may overlap, and drive limits are per call. `finish()` seals
admission and is idempotent. Ready work and timers already accepted are
preserved. Continue driving and, as needed, explicitly advance time to retire
them. Destroy the context only after all work is retired and concurrent calls
have returned. Destroying a context with queued work terminates.

## Blocking run loop

Call `run()` once, on a caller-owned thread. It drains its FIFO queue on that
thread and parks when the queue is empty and `finish()` has not been called.
Submission and `finish()` can run concurrently with the driver. `finish()`
is idempotent and can precede `run()`. It wakes the driver and leaves queue
admission open until the driver observes finishing and an empty queue
together. This lets a receiver submit additional work during drain. The
driver retires at that observation and no further operation may start on it.
Coordinate external submitters accordingly. A second `run()` or submission
after retirement violates the contract and terminates.

The loop destructor does not call `finish()`, drive work, or join a thread.
Ensure no driver or submitter is still using the loop before destroying it.
An unused loop needs no call to `run()`; destruction with queued work
terminates.
