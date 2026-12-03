# Structured scopes

Include `<sched-flow/ext/scope.hpp>` and link `sched_flow::extensions`
(`find_package(sched-flow CONFIG REQUIRED COMPONENTS extensions)`). The
interface is in `sched_flow::ext` and follows
[revision 1.1 §8](../../specs/sched_flow.spec.md#8-structured-scopes-and-spawned-work).

## Association, cancellation, and join

- `async_scope` describes the `get_token()`, `close()` and `join()` interface.
  An `async_scope_token` is a copyable, borrowed `nest` interface. Keep the
  scope alive while using its tokens or connecting or starting its join.
- `simple_counting_scope` and `counting_scope` are immovable. Use them as
  ordinary objects or bind them into explicit backing. A scope that has
  accepted an association must be joined before destruction, even if the
  count previously reached zero. Scope destruction never joins or drives
  work. Destroying a used scope before join is a contract violation.
- `token.nest(sender)` and `nest(sender, token)` acquire an association before
  returning. The nested sender captures the source by value. Moving it
  transfers the association; copying or connecting without consuming it
  attempts a new association. A consuming connection transfers the existing
  association. Failed association adds `set_stopped()` without connecting or
  starting the source. Keep a started nested operation alive until completion;
  it may be destroyed from its receiver.
- `close()` seals new associations without stopping accepted work. On a
  `counting_scope`, `request_stop()` requests cooperative stop and returns
  whether it made the first request. The child sees the union of the scope
  and downstream stop tokens. A registered callback is invoked at most once.
  Generic stop registration and deregistration use the token's ordinary
  synchronization; this interface does not certify protected runtime agents.
- `join()` returns a lazy sender that completes with `set_value()` or
  `set_error(scope_join_error::delivery_failed)`. Start exactly one join per
  scope, from outside work that contributes to that scope. An open scope
  can accept work after join starts, until the joined transition.

Both concrete scopes also provide `scope.try_join_from(env)`. Use it in work
that will await the join, with that work's live receiver environment:

```cpp
auto prepare = sched_flow::execution::read_env(
    [&scope](const auto &env) noexcept { return scope.try_join_from(env); });
```

The result is a `std::expected` containing the regular lazy join sender or
`scope_join_prepare_error::self_dependency` if the environment identifies
the target as an active enclosing scope. Preparation does not start or
reserve a join, acquire an association, allocate, block, or throw. A
preparation error gives no proof of quiescence. It does not prevent an
external coordinator from joining the scope.

Use the environment only while its originating operation and borrowed
resources are alive. Forwarding adapters can carry scope dependencies across
scheduler changes. An eager `spawn` or `spawn_future` forwards an environment
but starts with its own scope association. When a library control in that
producer retains additional scope retirement claims, its children also see
the identifiable scopes in that held plan. A leaf producer that only
forwards the environment does not acquire those claims. A generic query
result cannot supply scope identity. Opaque or custom retirement plans are
still acquired normally; preparation does not infer their scope identities.
A local `write_env` snapshot supplies ordinary properties and can supply a
retirement plan to a child that acquires it. Copying that snapshot into a
local overlay does not itself make its scopes active dependencies.
Raw callbacks and waits whose dependencies are introduced outside these
environments may also have no identifiable provenance.
A successful check means no matching dependency was identified. The usual
outside-work precondition still applies, including if the returned sender
is moved into a different dependency context. Keep the scope alive through
use of the returned sender and its operation.

Connection of a join requires the receiver's current scheduler even when the
scope is already empty. Connection prepares the operation for deferred
delivery. If started empty, join completes inline; otherwise, the last
retirement starts the already connected delivery operation. The join sender
does not advertise a completion scheduler. It masks the receiver's stop token.
An independent scheduler error or stopped result becomes `delivery_failed`,
and that completion, like success, proves child and receiver-tail quiescence.
Pre-start errors or destruction of an unstarted join do not prove quiescence.
For STATIC, use a nonthrowing delivery scheduler with preowned submission
records, such as the inline scheduler, manual execution context or
`run_loop.get_static_scheduler()`. Keep the resource available and drive it
until the join completes.

Scoped `when_all` and [cleanup](cleanup.md) compositions keep their retained
child controls associated until the controls' children and captures are
destroyed. `with_resource` also retains its own use-child retirement
notification so it can release the acquired resource in the usual order.

Concurrent association, close, stop, and join transitions synchronize on the
scope. Bookkeeping does not invoke user code while holding its lock.
Externally serialize destruction with calls that still access the owner or
its borrowed resources. Third-party senders must retire any private provider
or callback obligations according to their own completion contract.

## Eager work and futures

`spawn(token, source[, env])` eagerly starts a source whose only allowed
completions are `set_value()` and `set_stopped()`. It returns
`std::expected<void, scope_prepare_error>`. `spawn_future(token, source[, env])`
eagerly starts one producer and returns `std::expected` of a move-only result
sender. A closed or joined scope reports `{closed, scope}` before capturing or
starting the source. Both eager operations accept tokens from either built-in
scope and may complete inline.

The exception-enabled overloads select an allocator once, before capture and
connection: explicit `env` wins, followed by source attributes, then
`std::allocator`. The environment, when supplied, is captured by value and
provides forwarding queries to the source, with combined stop in a counting
scope. Allocation, environment capture, or source connection may throw before
start; reservations and constructed objects unwind. Any inputs already
forwarded to construction may have been consumed. The allocator is rebound to
own the producer and, separately, the future cache; borrowed allocator
resources must outlive deallocation, including an independently retained
cache. Forwarded child allocation policies remain the child's own contract.

The future stores decayed values and errors in its own cache and forwards
them as xvalues in one consuming connection. Hosted capture that can throw
adds `set_error(std::exception_ptr)`. STATIC requires each capture to be
nonthrowing. Starting a ready future delivers inline; starting a pending
future registers its receiver with the producer. Consumer stop is sampled
when the result becomes deliverable and maps delivery to `set_stopped()`.
It does not stop or destroy the producer, and does not by itself make a
pending future ready. Keep a started consumer operation until terminal
delivery. The cache and its stored values can outlive the scope; ordinary
borrowed pointers inside values still require their referents to outlive use.
Dropping the result sender does not stop the producer or keep the scope alive
after the producer retires.

## Checked caller-backed forms

| API | Requirements and ownership |
|---|---|
| `scope_requirements<Scope>()`, `try_make_scope<Scope>(storage)` | Query bytes and alignment without reserving or constructing. Bind one `simple_counting_scope` or `counting_scope`. A successful call returns a move-only `static_scope_owner<Scope>` with `*`, `->` and `reset()`. `reset()` has the same preconditions as destroying the scope. |
| `spawn_requirements<S, Env, Counting>()`, `try_spawn(operation, token, source[, env])` | Query one operation region, including the association, child state and callback-tail bookkeeping. Bind and eagerly start; success is `std::expected<void, scope_prepare_error>`. |
| `spawn_future_requirements<S, Env, Counting>()`, `try_spawn_future(operation, result, token, source[, env])` | Query independent operation and result regions. The returned future or consumer state keeps the result region bound after producer destruction. |
| `scope_storage(span)` and `idle()` | A noncopyable, caller-owned descriptor. Keep it outside its byte span. Keep both live until `idle()` reports retirement and the caller has synchronized with all users. The query is thread-safe and does not reserve anything. Rebinding requires a new successful checked call. |

Use the exact source category `S` and decayed explicit environment `Env`;
`Env` defaults to `execution::empty_env`. `Counting` defaults to `true`;
use `false` for `simple_counting_scope`. An empty result requirement for
`spawn` is `{0, 1}`. All backing is exclusive, mutable and independently
aligned. A checked error identifies a `scope_region` (`scope`, `operation`,
`result`) and a `scope_prepare_errc`: `closed`, `size_overflow`,
`short_backing`, `misaligned_backing`, `overlap` or `busy`. Validation checks
the supplied spans and descriptors before construction. Failed eager
preparation starts no source, consumes neither source nor environment, and
returns any unused backing claims.

These forms do not query or fall back to a heap allocator. Recognized
dependent operations use the checked operation reservation; opaque senders
must use their own fixed state or independently reserved backing. For STATIC
`nest`, use
[`try_prepare_static_connection`](static.md#checked-core-connection) on the
whole nested sender and receiver. A direct nonthrowing join can use an
ordinary typed operation, or the checked core boundary if its delivery
sender uses dependent operation storage. The library starts no thread;
retain borrowed objects and storage through their documented boundaries.
