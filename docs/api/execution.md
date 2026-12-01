# Execution leaf protocol

Include `<sched-flow/execution.hpp>` and link `sched_flow::core`. The
declarations below are in `sched_flow::execution`. This is the leaf
subset of [P2300R10], selected by [Sched-Flow revision 1.1] §§1–4, 6, A.
The installed manifest lists `leaf_protocol` under `partial_modules.execution`
and records `R10-NC23` as its profile basis and `A1` in its
`profile_amendment_ids`.

| Declaration | Contract |
|---|---|
| `receiver_t`, `sender_t`, `scheduler_t`, `operation_state_t` | Opt in with the nested type `receiver_concept`, `sender_concept`, `scheduler_concept`, or `operation_state_concept`, respectively. The alias names the corresponding marker or a public unambiguous derived type. |
| `set_value_t`, `set_error_t`, `set_stopped_t`; `set_value`, `set_error`, `set_stopped` | Call the corresponding nonthrowing member on a non-const rvalue receiver. Payload arguments follow the A1 forwarding rule below. `set_error` forwards one error of its original type. The calls preserve the member result. |
| `empty_env`, `get_env_t`, `get_env`, `env_of_t<T>` | Query an object's `get_env()` on a const lvalue view, or return an empty environment when that expression is absent. A member must be nonthrowing and return a destructible type. `env_of_t` preserves references; a referenced environment must stay valid for its required uses and `get_env` does not extend its lifetime. |
| `receiver<R>` | Recognizes a marked, movable non-final receiver constructible from `R` with a valid environment. Copyable lvalues are supported. |
| `receiver_of<R, Signatures>` | Requires `receiver<R>` and support for every listed completion on an unqualified receiver rvalue. |
| `sender<S>` | Recognizes a marked, movable sender constructible from `S` with valid attributes. Opaque senders need no decomposition. |
| `completion_signatures<Sigs...>` | A set of function types `set_value_t(Values...)`, `set_error_t(Error)`, or `set_stopped_t()`. Value and error parameters may be objects or references. |
| `get_completion_signatures_t`, `get_completion_signatures`, `completion_signatures_of_t<S, Env = empty_env>` | Require a model of `sender<S>`. Discover the return type of `s.get_completion_signatures(env)` using the supplied cv/ref categories, or the nested `completion_signatures` type if the member expression is absent. Querying the signatures does not execute the member, run a transformation, or start work. |
| `sender_in<S, Env = empty_env>`, `sender_to<S, R>` | Require valid completion signatures in `Env`, or in the receiver's environment with support for every signature and a valid connection, respectively. |
| `connect_t`, `connect`, `connect_result_t<S, R>` | Read the receiver environment and forward the sender and receiver to the sender's member `connect`. Connection alone does not submit work; its result must model `operation_state`. Its exception specification follows the member call in this slice. No move of an operation-state prvalue is required. |
| `operation_state<O>`, `start_t`, `start` | The state is a marked object type with nonthrowing lvalue `start`. The CPO starts the actual lvalue state and preserves the member's result, which may be non-`void`. It requires no copy or move operations. |
| `schedule_t`, `schedule`, `schedule_result_t<Sch>`, `scheduler<Sch>` | `schedule` forwards the scheduler expression to its `schedule()` member and preserves its result and exception specification. The scheduler concept checks opt-in, copy construction, equality, and that the schedule sender's value-completion query yields the scheduler type when materialized. The returned scheduler must compare equal to the original and identify the same execution resource. |
| `get_completion_scheduler_t<Tag>`, `get_completion_scheduler<Tag>` | Obtain the completion scheduler for one of the three completion tags via the sender attributes' nonthrowing `query` on a const lvalue. Returns the member's scheduler result as-is; there is no fallback. This is a forwarding query. A sender that provides it guarantees completion for the named channel on that scheduler's resource. |

`forwarding_query`, `get_stop_token`, and the corresponding tags and stop
types are the shared `sched_flow` declarations from
[Stop tokens](stop_token.md). The leaf dispatch uses named members. Signature
discovery and connection currently share identity transformation; domain
customization, environment composition, signature transforms, algorithms,
and scheduler resources are separate work. There is no coroutine fallback.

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

The standalone header supports applicable nonthrowing, caller-storage forms
with exceptions disabled. Opaque user operations must provide their own
resource guarantees. This does not advertise an implemented STATIC or
R10-NC23 profile.

[P2300R10]: https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p2300r10.html
[Sched-Flow revision 1.1]: ../../specs/sched_flow.spec.md
[R10-NC23 amendment A1]: ../../specs/sched_flow.spec.md#12-source-priority-and-compatibility
