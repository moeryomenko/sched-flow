# Bounded queues (QUEUE)

Include `<sched-flow/ext/queue.hpp>`. Installed consumers request the
`extensions` component of `sched-flow` and link `sched_flow::extensions`.
The feature manifest lists `QUEUE` and its checked caller-backed forms.

## Construction and lifetime

`sched_flow::bounded_queue<T>` is an immovable FIFO. `T` must be a
non-cv object type constructible from `T&&` with a nonthrowing destructor.
`value_type` is `T`; `capacity()` returns the immutable element capacity.

- `bounded_queue(capacity, limits = {})` allocates the element ring once,
  at construction. Zero capacity throws `std::invalid_argument`; allocation
  failures propagate. This constructor requires exceptions.
- `try_from_storage(std::span<std::optional<T>>, limits = {})` constructs
  the queue in a `std::expected` without allocating. The error
  `queue_storage_error::empty` rejects zero capacity;
  `queue_storage_error::occupied` rejects an engaged slot. Supply an
  exclusively borrowed span of live optionals. Keep its storage alive and
  leave the slots untouched until queue destruction, which disengages any
  remaining elements. The span and address must stay fixed.

Methods may be called concurrently. Construct before sharing the queue.
Close it and retire all referencing senders, operations and callbacks before
destroying it. Closing does not wait for outstanding scheduled delivery.
Destroying an unstarted operation releases its reservation without modifying
the FIFO. A started operation must be kept alive until its terminal
completion, which may destroy its own operation facade.

## Synchronous operations

| API | Result |
|---|---|
| `push(const T&)`, `push(T&&)`, `emplace(args...)` | Wait for space; return `true` after insertion or direct handoff, or `false` on closure. |
| `pop()` | Wait for a value; return `std::optional<T>`, empty when closed and drained. |
| `try_push(...)`, `try_emplace(args...)` | Return `queue_status`: `success`, `full`, `closed`, `busy` or `busy_async`. |
| `try_pop()` | Return `std::expected<T, queue_status>`: a value or `empty`, `closed`, `busy` or `busy_async`. |
| `close()`, `is_closed()` | Close idempotently and query closure. Closing wakes synchronous waiters and resolves pending asynchronous waiters; buffered values remain available to pop. |

`busy` indicates queue lock contention. `busy_async` means the operation
would have to start an asynchronous counterpart's delivery. A `try_*`
call neither waits for the queue lock nor runs a receiver or scheduler.
An unsuccessful insertion status does not move from the argument.
`empty` and `full` describe the state observed by this call, which may
already have changed on return. No additional spurious empty/full
failures are introduced.

Do not call blocking `push`, `emplace` or `pop` on an execution agent whose
progress is needed by the queue. The selected constructors and destructors
of `T` can execute under the queue lock; they must not reenter it or create
a lock dependency cycle. An insertion construction failure leaves the
queue unchanged. A pop that throws while moving out a claimed element
consumes that element. `try_*` is `noexcept` when its selected construction
is nonthrowing.

Deposit and claim points share a single sequentially consistent order
across queue instances and element types. The per-queue lock serializes
the FIFO, and an SC atomic read-modify-write at each deposit and claim
places that action in the program's SC order. Direct handoff records the
deposit followed by the claim under the same queue lock. These guarantees
apply to queue actions; receivers on different schedulers may finish in a
different order. Synchronous waiters have no fairness guarantee.

## Asynchronous operations

`async_push(const T&)` copies and `async_push(T&&)` moves into an owning,
lazy sender. `async_emplace(args...)` constructs the owned `T` immediately.
Their exception specifications reflect the corresponding construction.
`async_pop()` builds a lazy sender without allocating. Connect these
senders as rvalues.

The receiver environment must provide `execution::get_scheduler`.
Connection reserves state and connects the scheduler's delivery operation
before a waiter can be published or commit. Stop registration must be
nonthrowing and support deregistration on its callback thread. The receiver
must be nothrow movable. Keep its stop source alive until registration is
retired and any concurrent request against that source has returned.
Delivery uses the receiver's scheduler with receiver stop masked: queue
stop is arbitrated under the queue lock and an independent delivery
scheduler stop cannot erase an already committed action.

| Completion | Meaning |
|---|---|
| `set_value()` / `set_value(T)` | Push committed, or pop obtained its value. |
| `set_stopped()` | Stop won before commitment. A parked waiter is removed. |
| `set_error(queue_status::closed)` | Push against a closed queue, or pop against a closed, drained queue. |
| `set_error(queue_resource_error::exhausted)` | No admitted operation state fit the limits. Reported inline on `start`; no waiter, delivery child or admitted payload was retained. |
| `set_error(std::exception_ptr)` | A potentially throwing payload move failed. A claimed pop remains consumed. |
| `set_error(queue_delivery_error)` | The scheduler failed (`cause == queue_delivery_cause::scheduler_error`) or stopped independently (`scheduler_stop`). `committed` records whether the queue action already took effect. Provider-specific errors are normalized to the cause; an undeliverable popped value is destroyed. |

The last channel supersedes the queued outcome when scheduling fails. A
committed delivery error is unsafe to retry as if the action had not
happened. Exceptions in sender construction or hosted `connect`, including
delivery connection exceptions, propagate before an action can commit.
Receiver completion, scheduler start and stop deregistration all run
outside the queue lock. Ordinary callback deregistration can synchronize
with another thread; the queue does not provide a protected-runtime
callback retirement service.

## Storage limits and allocation

The immutable `queue_limits` defaults are 64 connected operations and
64 KiB of admitted operation-state bytes per queue. Set either to zero
to disable asynchronous admission. Each successful connection is charged
before constructing its state and remains charged until the state is
destroyed, including before start, while waiting, after commitment during
delivery, or while the completed facade still retains it. The charge
includes the waiter, payload/result slot, receiver, stop registration,
connected delivery state and any declared nested caller-backed state.
The waiter links belong to these states; there is no overflow buffer.

Hosted connections use a retained allocation per admitted operation.
Heap allocator bookkeeping and resources of a user-supplied payload or
scheduler are outside the queue's operation-state byte limit. Captures in
arbitrary sender graphs are caller-owned until the queue admits a
connection, and a rejected facade only retains its caller's receiver.
The queue does not query a receiver allocator.

Use the checked `try_from_storage` element ring and
[`static_connection_requirements` / `try_prepare_static_connection`](static.md)
with nonthrowing element, receiver, callback and scheduler operations for
the caller-backed, exceptions-disabled form. The queue performs no dynamic
allocation on this path. The receiver's chosen scheduler and payload must
meet their own allocation and lifetime requirements.
