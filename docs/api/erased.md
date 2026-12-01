# Explicit erasure

Include `<sched-flow/ext/erased.hpp>` and link `sched_flow::core`. The types
below are in `sched_flow::ext`. The optional ERASED boundary follows
[design §12.3](../../specs/sched_flow.spec.md). The installed manifest lists
the implemented forms under `partial_modules.ERASED`.

| Boundary | Environment and queries | Storage and allocation |
|---|---|---|
| `any_receiver<Signatures, EnvContract>` | `get_env()` returns a view exposing exactly `EnvContract`. | Copyable, non-owning view of a mutable lvalue receiver. No capture bytes or allocation. |
| `any_sender<Signatures, EnvContract>` | Public sender attributes are empty. The concrete sender receives the contracted receiver environment and uses its own ordinary domain/signature/connection protocol. | Move-only, owning sender. Concrete models fit `inline_capacity` (128 bytes) and `inline_alignment` (`alignof(std::max_align_t)`). There is no model storage fallback. |
| `any_scheduler<Signatures, EnvContract>` | Preserves `get_forward_progress_guarantee`. Its scheduled sender exposes only `get_completion_scheduler<set_value_t>`, returning the erased scheduler. | Copyable, non-owning view of a scheduler lvalue. No capture bytes or allocation; the scheduled sender uses the same inline sender capacity/alignment. |

`EnvContract` defaults to `erased_queries<>`. Declare zero-argument member
queries with `erased_queries<Result(Query), ...>`, with no duplicate keys.
The exact result type must match and lookup on the receiver's const
environment must be nonthrowing. Query keys are forwarded by const reference.
Reference results require an lvalue environment and the referenced objects
must remain alive while borrowed. `get_env()` itself only creates a view;
each supported lookup calls the concrete receiver's `get_env()` and then its
query. The lookup does not use a query result as allocator authorization.
Unlisted queries have no erased customization. Core defaults still apply
where defined, such as the never-stop default for an unlisted stop token.
An erased scheduler requires nonthrowing `schedule() const`, equality and
progress lookup (if customized). Its default `Signatures` is
`completion_signatures<set_value_t()>`. Scheduler equality delegates within
the same concrete scheduler type; different concrete scheduler types compare
unequal. Keep the concrete scheduler alive at a stable address, with its
resource identity unchanged, while any view, scheduled sender or returned
attributes can still refer to it.

`Signatures` is a `completion_signatures` list: the concrete sender's
transformed signatures in the contracted environment must be a subset.
The erased receiver routes only declared channel and payload categories. In
the forwarded call, object arguments arrive as xvalues; reference arguments
retain their cv/ref types. A model must use the declared categories exactly;
erasure performs no implicit payload conversion or copy. Signatures that
would produce duplicate forwarded calls are rejected. The receiver target
must accept all declared completions nonthrowingly. A standalone receiver
view and its environment are borrowed: keep the target in place until the
last use. Copies name the same target and do not permit multiple terminal
invocations for one connection.

## Connection and lifetime

For `any_sender` and the sender returned by `schedule(any_scheduler)`:

- `requirements<R>() const noexcept` returns
  `std::expected<erased_storage_requirements, erased_storage_error>`. Use the
  exact receiver argument category (`R` for an rvalue, `R&` for an lvalue).
  The result gives `bytes` and `alignment` for a single region containing
  the receiver capture and concrete operation. It includes any padding and
  checks arithmetic overflow, and performs no allocation, connection or
  user callback. Layout can vary across models and builds.
- `connect_checked(std::span<std::byte>, R&&) & noexcept` returns
  `std::expected<erased_operation, erased_storage_error>`. The span must
  designate exclusive contiguous writable storage, disjoint from the
  source and the receiver argument. The base must meet the reported
  alignment and the span must have at least the reported byte extent. No
  allocation, fallback, terminal receiver invocation or start occurs here. The
  error identifies the affected region or source: `empty_sender` for an
  already moved-from or consumed sender, `size_overflow` for layout or range
  overflow, `short_backing` for insufficient extent, and
  `misaligned_backing` for an invalid base alignment. On failure neither
  argument is consumed, no outer domain transform runs, and the caller can
  retry with valid arguments and corrected backing.
- In an exception-enabled consumer, `execution::connect(std::move(sender),
  receiver)` performs the ordinary outer domain selection and
  transformation before calling the sender's member. If it reaches the
  erased allocating member, that member uses the global throwing allocator
  for one region, selecting aligned allocation when required. Its
  `std::bad_alloc` is raised before the member consumes the erased sender
  or captures the receiver. A default or identity transform that leaves
  both arguments untouched permits retry after allocation failure. A user
  transform can consume the original sender or have other side effects
  before allocation; the CPO cannot undo those effects. There is no
  implicit fallback from `connect_checked` to this route. Compile
  translation units sharing erased types with consistent exception settings.

After storage preparation succeeds on either path, the concrete model
connects through `execution::connect` using the contracted receiver
environment. This concrete domain dispatch is separate from the outer
domain dispatch for the hosted CPO.

Construction and connection require nonthrowing sender capture, model move,
receiver capture, concrete connection, and destruction. Successful
connection consumes the sender and constructs the concrete operation
directly at its final address. The model's connection must own the captures
it needs after the sender and the receiver-view argument are destroyed.
An `erased_operation` is a move-constructible unique owner of the constructed
objects. Moving it transfers ownership without moving the receiver or state.
The owner destroys the operation before the receiver, exactly once. It
releases memory only for the hosted allocating route. The caller retains
physical ownership of a checked span and cannot reuse it until destruction.

Call `execution::start(owner)` once on a live owner. Start incurs one erased
dispatch and forwards to the concrete operation. Completion placement, stop,
progress, and effects follow the underlying operation under the contracted
environment. An unstarted owner can be destroyed without submitting work.
Keep started state alive until its terminal boundary. A receiver can destroy
the owner inline where the concrete operation permits it; after dispatch
the wrapper does not access the owner or state. Concurrent calls or
ownership transfers require external synchronization subject to the concrete
operation's lifetime rules. The wrappers add no synchronization or waits;
user/model code and the hosted allocator retain their own behavior.

The checked forms are usable with exceptions disabled for compatible models
as an explicit extension to the [STATIC resource rules](static.md). Callers
must use models that obey their declared resource restrictions; `noexcept`
alone does not establish that opaque code is allocation-free. Ordinary
typed sender chains do not use this module or incur its storage or dispatch
costs.
