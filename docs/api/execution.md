# Execution protocol and domains

Include `<sched-flow/execution.hpp>` and link `sched_flow::core`. The
declarations below are in `sched_flow::execution` unless stated otherwise.
They implement the leaf and domain subset of [P2300R10] selected by
[Sched-Flow revision 1.1] §§1–4, 6, A. The installed manifest lists
`leaf_protocol`, `domains`, `environment_queries`, and
`completion_signature_transforms` under `partial_modules.execution`. It
records `R10-NC23` as the profile basis and `A1` and `A2` as profile amendments.

| Declaration | Contract |
|---|---|
| `receiver_t`, `sender_t`, `scheduler_t`, `operation_state_t` | Opt in with the nested type `receiver_concept`, `sender_concept`, `scheduler_concept`, or `operation_state_concept`, respectively. The alias names the corresponding marker or a public unambiguous derived type. |
| `set_value_t`, `set_error_t`, `set_stopped_t`; `set_value`, `set_error`, `set_stopped` | Call the corresponding nonthrowing member on a non-const rvalue receiver. Payload arguments follow the A1 forwarding rule below. `set_error` forwards one error of its original type. The calls preserve the member result. |
| `empty_env`, `get_env_t`, `get_env`, `env_of_t<T>` | Query an object's `get_env()` on a const lvalue view, or return an empty environment when that expression is absent. A member must be nonthrowing and return a destructible type. `env_of_t` preserves references; a referenced environment must stay valid for its required uses and `get_env` does not extend its lifetime. |
| `receiver<R>` | Recognizes a marked, movable non-final receiver constructible from `R` with a valid environment. Copyable lvalues are supported. |
| `receiver_of<R, Signatures>` | Requires `receiver<R>` and support for every listed completion on an unqualified receiver rvalue. |
| `sender<S>` | Recognizes a marked, movable sender constructible from `S` with valid attributes. Opaque senders need no decomposition. |
| `completion_signatures<Sigs...>` | A set of function types `set_value_t(Values...)`, `set_error_t(Error)`, or `set_stopped_t()`. Value and error parameters may be objects or references. |
| `get_completion_signatures_t`, `get_completion_signatures`, `completion_signatures_of_t<S, Env = empty_env>` | Require a model of `sender<S>`. Discover signatures after late transformation. For opaque senders, use the forwarded environment to select the `get_completion_signatures(env)` member, or use the nested `completion_signatures` type if the member expression is absent. Inline expressions use the A2 typed-discovery rule below. Discovery evaluates neither the member nor the transformation. |
| `sender_in<S, Env = empty_env>`, `sender_to<S, R>` | Require valid completion signatures in `Env`, or in the receiver's environment with support for every signature and a valid connection, respectively. |
| `connect_t`, `connect`, `connect_result_t<S, R>` | Read the receiver environment, apply the same late transformation used for signature discovery, and call the resulting sender's `connect` member with the forwarded receiver. Returns an `operation_state` without submitting it or moving a prvalue result. The exception specification accounts for the domain, transformation, and member call. |
| `operation_state<O>`, `start_t`, `start` | The state is a marked object type with nonthrowing lvalue `start`. The CPO starts the actual lvalue state and preserves the member's result, which may be non-`void`. It requires no copy or move operations. |
| `schedule_t`, `schedule`, `schedule_result_t<Sch>`, `scheduler<Sch>` | `schedule` forwards the scheduler expression to its `schedule()` member and preserves its result and exception specification. The scheduler concept checks opt-in, copy construction, equality, and that the schedule sender's value-completion query yields the scheduler type when materialized. The query result must also model `scheduler` in its original cv/ref category, including when that differs from the category used to call `schedule`. The returned scheduler must compare equal to the original and identify the same execution resource. |
| `get_completion_scheduler_t<Tag>`, `get_completion_scheduler<Tag>` | Obtain the completion scheduler for one of the three completion tags via the sender attributes' nonthrowing `query` on a const lvalue. Returns the member's scheduler result as-is; there is no fallback. This is a forwarding query. A sender that provides it guarantees completion for the named channel on that scheduler's resource. |

### Environment queries

| Declaration | Contract |
|---|---|
| `sched_flow::get_allocator_t`, `sched_flow::get_allocator` | The environment's nonthrowing allocator query; there is no fallback. The result must satisfy the R10 simple allocator requirements. This query does not allocate. |
| `get_domain_t`, `get_domain` | The nonthrowing domain query on attributes, environment, or scheduler. Returns the member's result; there is no query fallback. Domain selection is a separate step. |
| `get_scheduler_t`, `get_scheduler`; `get_delegation_scheduler_t`, `get_delegation_scheduler` | Obtain the current or delegation scheduler through the respective nonthrowing environment query. Each result must model `scheduler`. An absent query has no fallback. |
| `forward_progress_guarantee`, `get_forward_progress_guarantee_t`, `get_forward_progress_guarantee` | Report `concurrent`, `parallel`, or `weakly_parallel` for a scheduler's execution agents. With no scheduler query, return `weakly_parallel`. A supplied query must be nonthrowing and return the enum. |

Queries above use a const lvalue view. The allocator, domain, both scheduler
queries, and completion-scheduler queries are forwarding queries. The
forward-progress query is not forwarding. `forwarding_query`, `get_stop_token`
and their tags are in `sched_flow`; see [Stop tokens](stop_token.md) for
classification and the unstoppable default. A query type can opt in by
deriving from `forwarding_query_t` or providing a constant classification
member. A member can also opt out of inherited forwarding. Type-based
classification needs no default constructor; the actual query still receives
the caller's key. Environment composition checks whether the local
environment actually has a `query` member for the key, so `get_stop_token`'s
fallback cannot hide a parent's token.

When a query member expression is well-formed, its nonthrowing and
result-type requirements still apply during type-only discovery. A query
that violates either requirement cannot select an absence fallback.

### Domain customization

| Declaration | Contract |
|---|---|
| `default_domain` | `transform_sender` calls the expression tag's member if available; otherwise it forwards the sender. `transform_env` calls the expression tag's environment member if available; otherwise it returns the environment, preserving an lvalue or materializing an rvalue. `apply_sender` calls the algorithm tag's member. |
| `transform_sender(domain, sender[, env])` | For each step, prefer `domain.transform_sender` and fall back to `default_domain`. A step with an environment passes it as a const lvalue. A result of the same unqualified sender type is the fixed point; that final transformation still runs. Other results repeat in the same domain. Repeated types, non-sender results, and chains exceeding 64 type-changing steps fail through constraints. |
| `transform_env(domain, sender, env)` | Prefer the domain member; otherwise use `default_domain`. Forwards both arguments and requires a nonthrowing customization returning a queryable environment. An adaptor calls this explicitly where it needs an adjusted environment. Root `connect` and signature discovery pass the original receiver environment to the late transformation. |
| `apply_sender(domain, tag, sender, args...)` | Prefer the domain's member; otherwise use `default_domain`. Uses the default-constructed algorithm tag and forwards sender and extra arguments. It is unavailable when neither call is valid. The selected call defines the result, effects, and exception behavior. |

R10 early selection uses the sender attribute domain, then the common
domain of its available value, error, and stopped completion schedulers,
then `default_domain`. Late selection also checks the receiver environment
domain and the domain of its current scheduler before falling back to
`default_domain`. Incompatible completion-scheduler domain types provide no
common candidate. Selection does not evaluate query values. It still
diagnoses a considered query that violates a nonthrowing or scheduler-result
mandate. The selected domain type is default-constructed. R10's late
destination-scheduler selection for expressions tagged `continues_on_t`
is reserved for that adaptor; this slice does not provide `continues_on`.

Domain objects are passed by value. Recursive type-changing steps copy the
domain. A reference returned by a transform must stay valid for its
consumer. When the standalone `transform_sender` follows a chain containing
a value intermediate and the final customization returns a reference, it
materializes the final sender before the intermediate dies. This requires
construction from that reference and can throw. Connection consumes the
final expression while intermediates are alive. A final prvalue directly
initializes an explicit by-value object parameter without an extra move;
a final reference retains its original cv/ref category.

### Decomposition

`tag_of_t<S>` is the decayed type of the first component; `decompose_sender(s,
fn)` forwards the tag, data, and zero or more children to `fn`, returning its
result with the selected call's exception specification. Decomposition
neither copies a component nor extends its lifetime by itself. The profile
recognizes library expressions and the following opt-ins:

- For a tuple-like type, supply `std::tuple_size` and the matching indexed
  accessors. `get<I>()` members take precedence over `get<I>(s)` found by
  argument-dependent lookup (including the standard tuple accessors).
- To opt in explicitly, specialize
  `sched_flow::execution::sender_decomposition<UnqualifiedSender>` with a
  `static constexpr std::size_t size` of at least two and static function
  templates `get<I>(s)` for each supported cv/ref category, indexed from zero.
  The trait takes precedence over tuple-like access. Access must correspond
  to the advertised tag, data, and child components.

Arbitrary aggregate decomposition is outside the C++23 profile. Opaque
leaves can implement the ordinary member protocol without opting in and
have no `tag_of_t`. There is no coroutine fallback or later completion-domain
protocol.

### Completion-signature utilities

| Declaration | Contract |
|---|---|
| `value_types_of_t<S, Env, Tuple, Variant>` | Apply `Tuple` to the arguments of each value signature, then `Variant` to the resulting alternatives. The defaults use tuples of decayed values and a variant with duplicate alternatives removed. |
| `error_types_of_t<S, Env, Variant>` | Apply `Variant` to the error types. The default decays the types and removes duplicates. |
| `sends_stopped<S, Env>` | True when the discovered signature set contains `set_stopped_t()`. |
| `transform_completion_signatures<Input, Additional, SetValue, SetError, SetStopped>`; `transform_completion_signatures_of<S, Env, ...>` | Replace each value or error signature using the supplied alias, include `SetStopped` only if the input can stop, then union the result with `Additional`. The default preserves each signature and removes duplicates. `_of` first discovers signatures in `Env`. Transforms must yield valid `completion_signatures` sets. |

`Env` defaults to `empty_env` in the sender-based utilities. An empty
value or error channel yields a non-default-constructible sentinel with
the default variant. Custom tuple and variant templates receive the exact
declared arguments, including references. These utilities do not create
payloads, add error channels implicitly, or start operations.

### Completion payload forwarding (A1)

[R10-NC23 amendment A1] applies ordinary C++23 perfect forwarding to the
payload arguments of `set_value` and `set_error`. Lvalues keep their
cv-qualification and lvalue category. An object prvalue materializes when
it binds at the CPO boundary and is forwarded as an xvalue. The selected
member call, including any by-value parameter initialization from the
forwarded payload, must be well-formed and nonthrowing.

A direct member call can initialize an immovable by-value parameter from
a same-type prvalue through guaranteed elision. The corresponding CPO call
cannot initialize that parameter from the forwarded xvalue. A receiver can
accept the same immovable payload by a compatible reference instead.
This rule preserves typed errors and reference signatures. `connect`
can still construct an immovable operation-state result directly.

### Resources and lifetime

The protocol adds no allocation, locks, scheduling, or thread creation
around a customization. The sender and scheduler define capture ownership,
the behavior of their members, and any resource use. Concurrent calls are
subject to those contracts; scheduler copy, destruction, equality, swap,
and scheduling must not introduce data races. Copy, destruction, equality
and swap of a scheduler must not exit by throwing; destruction must not
wait for scheduled receivers to complete.

Start a connected state once and keep it alive through the start of
terminal delivery. Completion may occur inline and the receiver may
destroy the state in its completion member. Producer code must retire its
state-dependent work and release locks before delivery, and must never
dereference the state afterward. Both the state and any by-reference
payloads, environments, and stop tokens obey the leaf operation's documented
lifetime contract. User copies or other materializations of payloads and
receivers are governed by the selected member signatures.

### Inline senders and continuation adaptors

The [result normalization reference](sync_wait.md) also covers `into_variant`,
`stopped_as_optional` and `stopped_as_error` from this header.

These objects and their corresponding `_t` types are in
`sched_flow::execution`. Factory calls capture arguments but do not start
operations. The factories complete on the thread that calls `start`.

| API | Start or completion behavior |
|---|---|
| `just(values...)` | Own decayed values. Deliver them by moving from state in argument order; `just()` sends an empty value completion. |
| `just_error(error)` | Own one decayed error. Deliver it by moving from state as its original error type. |
| `just_stopped()` | Deliver stopped without consulting the stop token. |
| `read_env(query)` | Own the query. At start, copy it and invoke the copy as an lvalue with the connected receiver's environment. Deliver the query result, including references. A query unsupported by that environment makes the default sender unavailable in it. The spelling is `read_env` (ERR-C01). |
| `then(sender, f)`, `upon_error(sender, f)`, `upon_stopped(sender, f)` | Own the child and callable. Invoke the stored callable as an rvalue when the child delivers value, error, or stopped, respectively. Forward the child's arguments with their original categories and forward unselected completions unchanged. |
| `then(f)`, `upon_error(f)`, `upon_stopped(f)` | Own the callable in a pipeable closure. Apply it as `closure(sender)` or `sender \| closure`. An lvalue closure copies the callable into the sender; an rvalue can move it. |
| `sender_adaptor_closure<Derived>`, `operator\|` | Derive a user closure from the corresponding CRTP base. `first \| second` owns both closures and applies `second(first(sender))`, forwarding the composed closure's cv/ref category to both operands. |

A `void` result sends an empty value completion. A returned reference is
delivered in its original category, and a returned sender or callable is a
value. The library does not start or invoke that result. A returned reference
does not extend the referent's lifetime, including references into the query
copy, receiver environment or operation state.

`read_env` passes `get_env(receiver)` directly to the query. A query taking
an immovable environment by value can accept a prvalue environment by
guaranteed elision. For an xvalue environment, a reference-taking query can
borrow the object; a by-value query that would need a deleted move is rejected
at connection.

The three continuation adaptors use the child's early domain and expose
forwarding child attributes. They connect the child with the forwarding
receiver environment. Forwarding views own prvalue environments and borrow
both lvalue and xvalue reference results without copying or moving the
referent. Completion signatures are computed for that same view and child
category. The connection applies the protocol's late domain transformation.
The default adaptors run inline with the child's completion and neither
schedule nor block on the child's behalf.

Under [R10-NC23 amendment A2], `sender_in<S, Env>` and
`completion_signatures_of_t<S, Env>` use the exact environment result type
for these inline expressions. Use `env_of_t<R>` to match a receiver. An object
type `E` denotes a prvalue; `E&` and `E&&` denote an lvalue and an xvalue.
The typed forms preserve cv-qualification. The standalone
`get_completion_signatures(sender, env)` CPO uses ordinary C++23 forwarding
and treats a forwarded rvalue as an xvalue. Use the typed forms if this
distinction affects a query.

[P2300R10] `[exec.getcomplsigs]` defines the test as
`decltype(new_sndr.get_completion_signatures(env))` with the original `env`
expression. C++23 forwarding-reference deduction cannot reproduce a
prvalue from that expression once bound. R10 `[exec.syn]` also defines
`completion_signatures_of_t` through `call-result-t`, which supplies
`declval<Env>()`, an xvalue for non-reference object types. The typed
inline-expression behavior above follows the connected receiver's actual
environment. A2 leaves opaque sender signatures and `connect` domain
selection unchanged.

With exceptions enabled, a throwing query copy, query call or selected
continuation call completes with `std::exception_ptr`. The corresponding
error signature is present only for a potentially throwing path.
Capture and connection exceptions propagate to the caller before `start`.
With exceptions disabled, capture, connection (including domain
transformation), and every applicable deferred call must be nonthrowing;
unsupported forms fail at the relevant constraints. Value results must be
nothrow destructible. Opaque user operations and custom domains remain
responsible for their stated contracts.

The default forms use typed, immovable state without heap allocation or
locking by the library. Caller and receiver duties follow the resource and
lifetime rules above. The manifest advertises these as partial facilities and
restricted STATIC forms.

### Dependent operations and execution transitions

These algorithms expose their corresponding `_t` types and CPO objects.
They capture senders, schedulers and closures by decayed value. Construction
does not start any work. The `let_*` and `continues_on` bound forms and
`on(scheduler, closure)` can be applied directly or piped. Lvalue closures
copy their captures; rvalue closures may move them.

| API | Start and completion behavior |
|---|---|
| `let_value(sender, f)`, `let_error(sender, f)`, `let_stopped(sender, f)` | Start the predecessor on the calling agent. Retain decayed arguments of the selected completion and invoke `f` as an rvalue with lvalue references to the retained values. Connect and start the returned sender on that agent. The result takes its placement from the returned sender. Forward every unselected channel and argument category unchanged. |
| `starts_on(scheduler, sender)` | Start the scheduler's work first. On successful scheduling, connect and start the child on that resource. Child completion can occur elsewhere. A scheduling error or stop is forwarded and the child is never started. |
| `continues_on(sender, scheduler)`, `schedule_from(scheduler, sender)` | Start the sender on the calling agent. Retain the completed channel and decay its arguments. Start the target scheduling operation and, on its success, deliver the retained arguments as rvalues on the target. An error or stop from target scheduling replaces the retained result on the agent that reported it. |
| `on(scheduler, sender)` | Require the receiver environment's current scheduler. Start the child on `scheduler`, then transfer its result back through the original scheduler. |
| `on(sender, scheduler, closure)` | Remember the child's value-completion scheduler if available, otherwise require the receiver environment's current scheduler. Start the child on the calling agent with that remembered scheduler in its environment, transfer its result through `scheduler`, apply the closure in the target context and transfer the closure's result back through the remembered scheduler. |

`let_*` selects the predecessor's early domain. The connected predecessor
sees forwarding receiver queries. The returned child sees the selected
predecessor completion scheduler as its current scheduler, or the
predecessor's domain attribute when no such scheduler is advertised. This
overrides the forwarding receiver environment. `starts_on` and
`schedule_from` select the target scheduler's early domain. `continues_on`
selects the sender's early domain and the target scheduler's late domain.
The scheduler-first `on` form selects the target early domain; the
closure form selects the sender's early domain. Both forms use late
customization before lowering to the default transitions.

Signatures use the connected sender category and effective environment.
`let_*` merges the returned senders' signatures with the unselected
predecessor channels. Transfers merge decayed source signatures with the
target scheduling errors and stopped channel. A transfer advertises the
target as value-completion scheduler; its stopped-completion scheduler
is advertised when the target scheduling sender guarantees that
placement. No error placement is promised. Scoped `on` does not advertise
a receiver-independent completion scheduler. Missing origin and invalid
child or closure compositions fail signature discovery and connection.

During factory or connection, exceptions from captures, domain hooks,
scheduler expressions or initial connections propagate to the caller.
After `start`, a potentially throwing `let_*` argument capture, callable
or returned-sender connection adds and can deliver `std::exception_ptr`.
A transfer adds that signature only for a potentially throwing result
capture; failure at that point completes on the predecessor agent
without starting the target schedule. `starts_on` and `on` inherit the
failure rules of their constituent operations. No adaptor originates a
stop request or checks a stop token independently; forwarding queries
make the receiver token available where the underlying operation
supports stop. Work already performed by a sender is not undone by a
subsequent capture or scheduling failure.

Ordinary HOSTED connections allocate one independent, immovable control
per `let_*` or `schedule_from`, including those used internally by
transitions. The [checked STATIC connection](static.md#checked-core-connection)
accepts explicitly supplied backing for nonthrowing compositions. In
both cases, live controls retain argument and child storage across
`start` and terminal delivery even when a receiver destroys the public
state. References to retained storage expire at delivery unless the
referent has an independent owner. A connected operation and all
scheduler resources must otherwise remain valid through their
outstanding work. The adaptors do not block waiting for work.

## Fan-in and shared work

See [fan-in, shared results and indexed work](fan.md) for `when_all`,
`when_all_with_variant`, `split` and core `bulk`.

[P2300R10]: https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p2300r10.html
[Sched-Flow revision 1.1]: ../../specs/sched_flow.spec.md
[R10-NC23 amendment A1]: ../../specs/sched_flow.spec.md#12-source-priority-and-compatibility
[R10-NC23 amendment A2]: ../../specs/sched_flow.spec.md#41-signature-discovery
