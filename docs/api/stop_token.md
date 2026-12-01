# Stop tokens

Include `<sched-flow/stop_token.hpp>` and link `sched_flow::core`. The
declarations below map the selected [P2300R10 stop-token vocabulary] to
`sched_flow`, directly under the root namespace. They use C++23 and do not
extend `std`.

| Declaration | Contract |
|---|---|
| `stoppable_token<Token>` | Checks for a nested `callback_type<Fn>` alias template, two `const` nonthrowing `bool` queries, nonthrowing copy construction, copyability, equality, and swapping. A modeling token compares by stop-state identity and implements the selected R10 registration and synchronization rules. |
| `unstoppable_token<Token>` | Refines `stoppable_token` when `!token.stop_possible()` is a constant expression that is true for the concept's `const Token` operand. |
| `stop_callback_for_t<Token, Fn>` | The type `Token::callback_type<Fn>`. This is the public alias spelling selected by ERR-C02. |
| `forwarding_query_t`, `forwarding_query` | Asks whether a query should cross a queryable adaptor. Uses `q.query(forwarding_query)` where available. That customization must be nonthrowing, return `bool`, and be usable in constant expressions when `q` is a constant expression. Otherwise the result is true exactly when the query type satisfies `std::derived_from<Q, forwarding_query_t>`. |
| `get_stop_token_t`, `get_stop_token` | Forwarding query. Calls `env.query(get_stop_token)` on a const lvalue view of the environment if the expression is well-formed; the expression must be nonthrowing and yield a `stoppable_token`. Otherwise returns `never_stop_token{}`. The customization owns its own result construction and resource behavior. |
| `stop_token_of_t<Env>` | The cv/ref-stripped type of `get_stop_token(std::declval<Env>())`. |

The two query objects pass the canonical `sched_flow` object to a
customization, even when the caller uses a copy of the object.

A `std::stop_token` without the selected nested callback interface requires
an explicit adapter. No standard-library token adapter is supplied here.

## `never_stop_token`

An empty value type. All instances compare equal. The static `constexpr`
queries `stop_possible()` and `stop_requested()` always return false.
`callback_type<Fn>` names an inert type explicitly constructible from a
`never_stop_token` and any initializer. It neither constructs nor invokes
`Fn`. These operations allocate no storage, do not wait, and do not throw.

## `inplace_stop_source` and `inplace_stop_token`

`inplace_stop_source` embeds its state. It has a nonthrowing `constexpr`
default constructor and cannot be copied or moved. `stop_possible()` is
always true; `stop_requested()` starts false. `get_token() const noexcept`
borrows the source without allocating or transferring ownership.

`inplace_stop_token` is a nonthrowing copyable value. Default construction
disengages it, so both queries return false. A token obtained from a source
reports `stop_possible() == true` and observes the source's stop request.
`swap()` exchanges associations; equality compares source identity, with
two disengaged tokens equal. `callback_type<Fn>` names
`inplace_stop_callback<Fn>`.

`request_stop()` atomically publishes the first request. The winning call
returns true and invokes the registered callbacks synchronously on its
calling thread, in unspecified order. Further calls return false, including
a call made by a callback on that source. An observing `stop_requested()`
that returns true acquires publication of the request; it does not wait for
callbacks to finish. Concurrent calls on the source and polling on
associated tokens are safe. Synchronize modification of a shared token
object with other access to that object.

Destroying the source does not request stop or retire callbacks. Keep the
source alive until source operations and registered callbacks have retired.
A token does not extend source lifetime: `stop_requested()` and registration
must happen before source destruction begins, and `stop_possible()` on an
associated token is portable only before the source's storage duration ends.
An immediately invoked callback is never registered and retains no source
dependency after its constructor returns.

## `inplace_stop_callback<Fn>`

The callback must be invocable in the `Fn` value category and satisfy
`std::destructible`. The registration has stable storage and cannot be
copied or moved. The explicit constructor takes an `inplace_stop_token` and
an initializer from which `Fn` is constructible; it is `noexcept` exactly
when that construction is nonthrowing. `callback_type` names `Fn`. The
deduction guide uses a by-value callable parameter to deduce `Fn`.

The constructor initializes the callable, including for a disengaged token.
For an associated token it registers the callable if no request has been
made; otherwise it invokes the callable immediately, before returning, on
the registering thread. Make all callback-visible state valid before the
constructor call. Invocation uses `std::forward<Fn>`; if it exits by throwing,
the program terminates. The library stores the callable in the registration
and does not allocate on its behalf.

Destruction removes a pending callback. If it is running on another thread,
destruction waits for that invocation's return before destroying the
callable. It does not wait for an unrelated callback to return. Destruction
by the callback on its own thread does not wait; after self-removal, the
invocation must no longer access the destroyed callable or registration.
Callbacks run without the registration lock held, so they can deregister a
pending callback or register another callback, which runs immediately if
the source is already stopped.

## Resource and execution limits

State and list links are stored in the source and registrations; no heap
allocation or additional thread is requested by these primitives. User
callables may impose their own resource requirements. The state uses a
mutex and atomic wait; notification and callback retirement may wait and
have no bounded-latency guarantee. These generic operations are not a
certified protected-worker retirement path. Stop is cooperative and says
nothing about an operation's outcome or effects.

The standalone header works with exceptions disabled for the nonthrowing
forms (`Fn` construction, invocation and destruction must be nonthrowing
when used under the STATIC contract). The installed feature manifest lists
the `stop` module and ERR-C02. This does not advertise an implemented
HOSTED or STATIC scheduling profile.

[P2300R10 stop-token vocabulary]: https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p2300r10.html#thread.stoptoken
