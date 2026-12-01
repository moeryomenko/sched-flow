# Hosted execution resources

Include `<sched-flow/hosted.hpp>` and link `sched_flow::core` for the
caller-driven resources in `sched_flow::execution`. The fixed thread pool
below also uses the [execution protocol](execution.md).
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

## Fixed thread pool

Include `<sched-flow/hosted.hpp>` and link `sched_flow::hosted` for
`execution::fixed_thread_pool(workers, capacity)`. Construction starts exactly
`workers` threads and allocates backing for `capacity` outstanding entries.
The limits are 1–256 threads and 1–1024 entries; invalid sizes throw
`std::invalid_argument`. Setup can throw allocation or thread-start errors;
partially started threads are joined before construction fails.

`get_scheduler()` returns `cpu::task_scheduler`, and
`get_vector_scheduler()` returns `cpu::vector_scheduler`. Both use the same
threads and entry capacity, model `execution::scheduler`, and advertise
weakly parallel progress. The handles are nonthrowing copy, equality, swap
and destruction values that borrow the pool. Sender attributes report the
originating handle for successful completion. The vector view selects a
placement route; its `schedule()` does not register a kernel, execute ISA
specific instructions, or classify a receiver chain.
The three-argument `fixed_thread_pool` constructor accepts
`fixed_pool_placement::portable` (the two-argument default) or the opt-in
Linux x86-64 `fixed_pool_placement::pinned_vector`; see
[registered vector dispatch](cpu.md) for placement and setup errors.

Both `schedule()` senders connect lazily into caller-owned immovable
operation storage and require nonthrowing receiver capture. `start()` makes
one nonblocking publication attempt. A full pool returns
`fixed_pool_error::queue_full`; contention returns `fixed_pool_error::busy`.
These errors and rejection after `finish()` complete inline (closure uses
`set_stopped`). Start each connected operation once. A caller that wants to
retry a `busy` result must connect a new operation.

Stop is observed before publication and again on the worker before value
delivery. Stop is cooperative: it does not preempt a receiver, and a request
after the last observation can race with value. The hosted sender does not
register a stop callback or wake a worker solely on a stop request. An
accepted operation may be destroyed from its terminal invocation; its queue
entry and permit are retired before invoking the receiver, outside internal
locks. A receiver can reenter the pool and must supply its own synchronization
for concurrent calls on different workers.

`finish()` seals both views, is idempotent and can run concurrently with
submission. It preserves accepted work and does not join. `join()` calls
`finish()` and waits for accepted work, including receiver calls, and all
threads to return. Destruction also joins. Call `join()` or destroy the pool
from an external coordinator; serialize calls to `join()` and keep the pool
alive through every other call and every use of its handles and senders.
Finite receiver work is necessary for drain. This standalone hosted resource
is separate from the caller-driven contexts and the integrated runtime.
It uses central CPU admission; distributed allowance settlement is a private
provider facility with no fixed-pool configuration option.
