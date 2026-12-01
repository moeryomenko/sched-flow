# Environment and cleanup adaptors

Include `<sched-flow/ext/cleanup.hpp>` and link `sched_flow::extensions`
from the `extensions` package component. The factories and their function
object types (`write_env_t`, `unstoppable_t`, `finally_t`, `finally_always_t`,
and `with_resource_t`) are in `sched_flow::ext`.

## Environment overrides

`write_env(sender, local)` connects the child with an environment that
first checks `local.query(key, args...)` and then checks the downstream
environment. An unsupported local query does not shadow a parent query.
The local environment is captured by value and stored at a stable address
before connecting the child. References into it remain valid throughout the
child operation and terminal delivery. User-supplied references inside the
local or downstream environment still require their original owners to live
long enough.

`unstoppable(sender)` is `write_env` with only the stop token overridden by
`sched_flow::never_stop_token`. It leaves unrelated queries available. This
does not convert a stopped completion caused by the child itself. Neither
factory supplies a default scheduler, changes the channels the child
declares in the joined environment, or schedules a hop.

## Cleanup after completion

```cpp
auto guarded = sched_flow::ext::finally_always(
    std::move(primary),
    sched_flow::ext::unstoppable(std::move(cleanup)));
```

`finally(primary, cleanup)` and `finally_always(primary, cleanup)` connect
cleanup before starting primary. Both pass the downstream forwarding
environment to their children. They capture the primary value, error, or
stopped result, then start cleanup. Cleanup may succeed only with an empty
value; its own error or stopped result replaces the primary result. Neither
adaptor masks stop by itself. Wrap cleanup in `unstoppable` when cleanup
must ignore external stop and its sender supports that use.

Primary values and errors are stored as decayed objects and delivered as
rvalues. A reference payload therefore calls the appropriate copy or move
constructor; the saved object does not keep its original referent alive.
If capture throws, `finally` completes immediately with
`std::exception_ptr` and skips cleanup. `finally_always` stores the exception
separately and starts cleanup exactly once. Successful cleanup forwards that
exception; cleanup error or stop still takes precedence.

Completion signatures depend on both children in the forwarding environment:
decayed primary outcomes, the cleanup's errors and stopped channel, and
`set_error_t(std::exception_ptr)` if primary capture can throw. The final
receiver runs on the completing cleanup agent, except that `finally`
reports a primary capture failure on the primary completion agent. Neither
adaptor promises a particular completion scheduler.

## Owned resources

`with_resource(acquire, use, release)` expects one owning handle type,
delivered as a value or mutable rvalue with nonthrowing ownership transfer.
Acquisition error or stop goes directly to the receiver; a partially
acquiring sender must clean up its own failure. `use(handle&)` and
`release(handle&)` are invoked as lvalues from the retained factories.

After acquiring, the adaptor installs the release operation before it calls
or connects `use`. The release factory and connection must be nonthrowing.
They may reserve capacity, but must leave the handle usable until release
starts. The release sender receives `never_stop_token`; it must declare
empty success, a typed error, or both, and must not declare stopped.
Managed close operations are suitable only when their explicit close
contract supplies these guarantees and any waiter or delivery quota is
already reserved before useful effects can commit.

The adaptor saves a decayed use outcome, destroys the use operation, and
then starts release once. If use-factory invocation or connection throws,
or if capture throws, release still runs and a successful release delivers
`std::exception_ptr`. A release error takes precedence over every use
outcome. Each release outcome must either release the native resource or
transfer it to a documented recovery owner. The adaptor does not infer a
recovery action from an error value or retry release.

Use completion may supply a reference that is copied into an independent
value before release. The resulting value or error must not contain a
pointer, view, reference wrapper, or other borrow invalidated by release.
An independently owning lease can escape. A user sender that hides retained
states behind its operation must ensure that destroying the use operation
ends all hidden borrows of the handle. Sched-Flow's retained child controls
participate in retirement through their forwarding environments; a custom
boundary must not erase that lifetime dependency while retaining borrows.
The use sender must obey the terminal completion contract: after handing off
its result it cannot access operation-owned state from a completion tail
that outlives that state.

The completion signatures combine acquisition failures, decayed use
outcomes, and release errors, plus `set_error_t(std::exception_ptr)` when
invoking or connecting use, or capturing its outcome, can throw. An
acquisition failure is delivered on the acquisition completion agent.
Otherwise the receiver runs on the release completion agent, which can
be the agent that retires use when release completes inline.

## Connection, storage, and threading

The factories only capture their arguments. They may throw when a capture
copy/move can throw. Hosted `connect` allocates one retained control per
adaptor and can propagate allocation and child connection errors before
start. `start` and receiver completion are nonthrowing. The adaptors use
operation-owned storage for child states, result alternatives, and the
independent capture-error slot. They do not query an allocator, create
threads, or allocate a release record after start. Each user sender,
callable, and payload still has its own cost and progress contract.

Checked STATIC connection via `<sched-flow/static-connect.hpp>` uses caller
backing for these controls and their participating nested controls. It
rejects insufficient storage before connection. This form requires
nonthrowing receiver and factory capture into the operation, nonthrowing
child connection, and nonthrowing retained-result capture where applicable.
For `with_resource`, invoking and connecting both post-acquisition factories
must also be nonthrowing. Supported forms compile with exceptions disabled.
The backing must outlive the operation and its terminal callback tail.

Connect each operation once and start it once. Keep the operation alive
until terminal delivery; its receiver may destroy its facade during that
delivery. Completion can occur inline or on another agent. Any application
state shared by the factories, children, or receiver must be synchronized by
the application. User cleanup, release, and destructors execute as
application work and can impose their own blocking or scheduling constraints.
