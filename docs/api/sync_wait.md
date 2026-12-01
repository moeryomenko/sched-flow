# Result normalization and synchronous waits

Include `<sched-flow/execution.hpp>` for the three adaptors in
`sched_flow::execution`. Include `<sched-flow/sync_wait.hpp>` for `sync_wait`,
`sync_wait_with_variant`, and their corresponding `_t` types in
`sched_flow::this_thread`.

```cpp
namespace ex = sched_flow::execution;
auto result = sched_flow::this_thread::sync_wait(
    ex::just(21) | ex::then([](int v) noexcept { return v * 2; }));
// result is an engaged std::optional<std::tuple<int>> containing 42.
```

## Adaptors

| API (and corresponding `_t` type) | Default completion |
|---|---|
| `into_variant(sender)` or `sender \| into_variant` | Each successful alternative becomes an owned `std::variant` holding one `std::tuple` of decayed arguments. Equivalent decayed tuples share one alternative. An empty successful argument list becomes `std::tuple<>`. Errors and stopped pass through; no successful channel is added to an error- or stop-only child. |
| `stopped_as_optional(sender)` or `sender \| stopped_as_optional` | A single nonempty successful signature becomes an engaged `std::optional`: one argument decays to its own type; multiple arguments become a tuple of their decayed types. Stopped becomes a disengaged optional on the value channel. Errors pass through. The normalized value must be storable in an optional. |
| `stopped_as_error(sender, error)` or `sender \| stopped_as_error(error)` | Stopped becomes an error containing the decayed, owned error. Values and existing errors pass through. |

The default adaptors own their child and, where applicable, the configured
error. An lvalue closure copies the error into the sender; an rvalue closure
can move it. Capture or connection can throw before `start`. Signature
discovery and connection use the same child category and forwarding view of
the receiver environment (ERR-C07). An inadmissible `stopped_as_optional`
composition fails in that environment: a child that sends `set_value()` or
has no successful channel needs explicit normalization. The adaptors support
the early and late sender domain hooks and the same expression decomposition
as `then`.

Default adaptors connect one child directly into immovable operation storage.
They start that child once, leave stop observation to it, and perform their
conversion inline on the completing agent. They do not schedule, block, or
commit additional work. Capturing a value or moving the configured error
during completion can report `std::exception_ptr` when the selected operation
may throw. Completion functions and destructors must be nonthrowing. There is
no adaptor allocation apart from user types and child operations. Owned
results are decayed objects; pointers and other borrowed handles do not
extend a referent's lifetime.

## Waits

`sync_wait(sender)` requires exactly one successful signature, including
`set_value()` for an empty tuple. Its result is `std::optional<std::tuple<...>>`
with decayed arguments. `sync_wait_with_variant(sender)` first determines
admissibility and the result from `into_variant(sender)` (ERR-C06). Its
result is `std::optional<std::variant<std::tuple<...>, ...>>`. The generic
waits reject error-only and stop-only senders. A stopped completion from an
admissible sender returns a disengaged outer optional.

Both functions select `apply_sender` in the input sender's early domain.
Customizations must return the exact result type and preserve the blocking
and completion contract. The default variant wait executes `into_variant`
once, consumes that sender with `sync_wait`, and unwraps the tuple.

The default wait connects and starts the child on the calling thread, then
drives a local `run_loop`. `get_scheduler` and `get_delegation_scheduler`
return that same loop scheduler; it is valid only for the duration of the
wait. Once a completion is published, the loop finishes and drains accepted
work. The input may complete on another agent. As with other receivers,
the child must cease all access to its operation state at terminal delivery.
The wait does not request or preempt cancellation. Do not call it on a CPU
worker or I/O owner when the operation needs that exhausted resource to
complete. The standalone wait has no managed-runtime worker identification.

An error completion containing a nonempty `std::exception_ptr` is rethrown;
`std::error_code` becomes `std::system_error`; other error objects are copied
into exceptions of their decayed type with `std::make_exception_ptr`. A null
exception pointer violates the error contract. Failure to capture a value or
construct the mapped exception is rethrown on the calling thread. Connect and
final result moves can also
throw directly. The default wait owns its result and operation on the calling
thread's stack, creates no worker, and adds no heap allocation except that
required by exception handling or by user code.

With exceptions disabled, the default adaptors constrain their own capture,
connect, and completion storage to nonthrowing operations. The default waits
are available only for senders with no error completion in the wait
environment and nonthrowing connection and result construction/movement.
Their local scheduler uses the run loop's error-free form. These restricted
waits do not certify the STATIC profile.
