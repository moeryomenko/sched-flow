# Fan-in, shared results and indexed work

Include `<sched-flow/execution.hpp>` and link `sched_flow::core`. These
facilities are in `sched_flow::execution`. A sender domain can customize
the core expressions.

| API | Default behavior |
|---|---|
| `when_all(senders...)` | Requires at least one child and at most one success signature per child. A child with no success signature is allowed. Connects every child before starting any child. Retains successful arguments as owned, decayed values and sends them in child order once all children complete. |
| `when_all_with_variant(senders...)` | Applies `into_variant` to each child, then joins them. For each successful child, the result contains one variant of its owned argument tuples. |
| `split(sender)` or `sender \| split` | Allocates and connects one shared source at construction. Each independent connection subscribes at `start`. The source starts at most once; subscribers observe the same cached outcome. The cache owns decayed payloads and delivers them by const reference. |
| `bulk(sender, shape, function)` or `sender \| bulk(shape, function)` | On success, invokes the stored callable as an lvalue for each index in `[0, shape)`, passing the original values as lvalues. The index is a value of the integral shape type. The default loop runs serially on the predecessor's completion thread; it then forwards the original result with its original value categories. Negative signed and zero shapes perform no calls. |

`when_all` requests sibling stop on error or stopped and waits for every
started child. An error takes precedence over stopped; either error may
win when several children report errors. An already stopped receiver may
complete stopped before any child starts. Otherwise even an inline child
failure cannot skip starting its siblings. A throwing payload capture
becomes `set_error(std::exception_ptr)`. Hosted allocation and child
connection failures propagate from `connect` before any work starts.
Deferred children can complete concurrently. No library lock is held
while calling a receiver.

The shared predecessor of `split` receives its own in-place stop token.
Both its typed signatures and its cache use this actual source environment
(ERR-C05). Subscriber environments cannot change the cache's result type.
An active subscriber's stop request may request stop of the shared source.
If the source has not yet been started, a stop request may cache stopped
without starting it. After publication, a late subscriber receives the
cached result inline. Delivery does not require the subscriber scheduler.
There is no isolated unsubscribe. A receiver must not assume that it owns
the result or that the referenced payload outlives its callback.
Hosted allocation or source connection may throw from `split`. A throwing
payload capture after start caches a `std::exception_ptr` error.

The default core `bulk` preserves error and stopped without invoking the
callable. A throwing call completes with `std::exception_ptr`; effects
from earlier calls remain. Core `bulk` takes no execution policy and is
separate from any policy-bearing extension.

Connected operations are immovable. Keep each started operation alive
until terminal delivery. Receivers may release their operation owner
during terminal delivery; the producer keeps retained results alive for
that callback. A split sender can be copied to connect new subscribers.
Concurrent operations must use separate subscriber states.

## Caller backing

With exceptions disabled, use `<sched-flow/static-connect.hpp>`.
`when_all` and `when_all_with_variant` use
[`static_connection_requirements` and `try_prepare_static_connection`](static.md#checked-core-connection)
to reserve the parent control and all concurrently live child state. A
nonthrowing `bulk` uses typed state and works with normal `connect` or
inside a checked composition.

| API | Contract |
|---|---|
| `static_split_requirements<S>()` | `constexpr` and nonthrowing. Use the exact source category (`S` for rvalues, references for borrows). Returns `std::expected<static_storage_requirements, static_storage_error>` with the cache, source state and nested source storage extent and base alignment, or `size_overflow`. |
| `try_prepare_static_split(cache, source)` | Nonthrowing. `cache` is a `static_operation_storage` borrowing exclusive backing for the shared source and result. Returns `std::expected` containing a copyable split sender or a storage error. Binding checks use the same error categories as checked core connection. A failed check neither consumes nor connects the source. A successful bind connects without starting it. |

Supply subscriber backing separately: either keep each concrete state
from `connect` in caller-owned typed storage, or use checked core connection
with a separate descriptor and region for each subscriber. The cache
descriptor and bytes must outlive all sender copies, subscriber states and
deliveries. Reuse the cache backing only once `cache.idle()` is true.

Checked forms require nonthrowing captures, transformations, connections,
result storage, callables and stop registration. They acquire no heap
storage or threads. A typed upstream error remains typed; the checked
forms do not add `std::exception_ptr` for eliminated capture and invocation
failures. Stop callback removal can wait for an in-flight notification on
another thread. These forms do not certify a protected runtime agent or
an opaque third-party sender.
