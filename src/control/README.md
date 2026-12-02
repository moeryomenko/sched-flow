# Operation control for CPU and provider runtimes

This private primitive implements the closing protocol in specification
§§6.2–6.5. It is not a queue, executor, or root admission ledger.

## Storage and ownership

- Construct the control record in stable storage before starting the operation.
  The runtime retains that storage independently of the public operation state
  through the last access by each control call or live token. Retirement
  snapshots notification data before publishing a transition that lets
  another thread reclaim the record.
  A caller racing close must already have this storage lifetime; a raw pointer
  obtained from the public operation is not sufficient. The notifier context
  has the same independent lifetime requirement.
- The runtime supplies the terminal anchor when constructing the record.
  The stored completion context must carry or designate the runtime's
  preexisting ownership of a started operation through delivery. The elected
  finalizer transfers that obligation into its detached ticket. The completion
  thunk retires all receiver and payload borrows as required before or during
  delivery, and must not dereference the public operation after the receiver
  call. Any callback tail uses separately owned data.
- Native requests and result storage retain their own ownership. A native
  request that can still access operation storage must hold a `work_ref` until
  its provider-specific retirement event. A result lease can outlive delivery
  without holding a `work_ref`.

The control methods are thread-safe; each token has one logical owner.
Moving a token across threads requires the queue, mailbox, or other carrier
to supply release/acquire publication. Moving does not change the reference
count. It is valid to remove a node and move its `work_ref` directly from the
queue to a worker, or from the worker to a reserved administrative record.

## Admission, drain and dispatch

1. `try_publish` reserves both a publisher and a work reference in one
   attempt. It can return `contended`; a provider that retries must use an
   already-reserved deferral slot or enforce a bounded retry policy. A
   publisher either retires with its unused reservation or moves the work
   reference into initialized queue/worker/native storage before retiring.
   The publisher remains counted even if its transferred work finishes first.
2. Both normal completion and cancellation call `seal`. Posts requiring a
   new useful guard fail after the seal. Root admission is separate: an
   accepted root may pass preowned descendant rights according to its own
   policy. On this record, bounded work or administrative continuations
   already holding references can transfer them after the seal; they cannot
   acquire new ones. The runtime provides the destinations before acceptance.
   CPU segment execution uses `work_ref::try_authorize_segment` under the
   ledger gate to order each useful commit against this same seal. See the
   [CPU admission ledger](../cpu/admission/README.md) for settlement and
   reference ownership.
3. The last publisher or the seal operation signals `progress::drain`.
   The elected `drain_ref` authorizes taking the snapshot and performing
   cleanup. A cleanup obligation can carry this ticket across a reserved
   control path. `complete` requires all snapshot/cleanup writes to be done;
   independent counted work may still be retiring.
4. The last retirement or cleanup completion signals `progress::finalizer`.
   Service claims the anchor once and transfers the detached ticket to
   receiver dispatch. Call `deliver` outside every scheduler lock, on the
   appropriate execution lane for application code. It detaches the
   completion fields before invoking the thunk and never reads the control
   record or public operation afterward. Reentrant close and destruction of
   the public operation are permitted. Drain and finalizer tickets must be
   consumed or transferred; dropping either obligation is a contract error.

The two `progress` signals use preallocated runtime notification and service
rights, never application queue space or traffic tokens. The supplied signal
function must be a bounded, nonthrowing internal notification, publish a
pending wake with release synchronization, and never run dispatch, cleanup
or user code inline. Service acquires the pending wake before attempting
the claim. Service may poll as well; an observed wake can be stale if a
different service claimant already acted. A notifier can still be returning while
service makes progress, so retiring public operation storage never retires
the notifier. The primitive does not provide a public blocking wait.

## Ordering and bounds

Both counts and all phase flags share a single lock-free 32-bit atomic.
Admission is one load and at most one CAS, with no retry loop. Each counter
is independently limited to the configured capacity (at most 16,383).
Abandonment subtracts both units; otherwise, unique tokens retire each unit
once. Neither a full count nor a decrement can carry into another field.
Destructing an ordinary work or publisher token performs at most one RMW
and bounded internal notification; moving one performs no RMW. These are
algorithmic attempt bounds, not a platform-independent latency guarantee.

In the atomic modification order, the seal takes effect before drain
readiness, and zero publishers and a seal make that readiness permanently
true. The later of cleanup completion and last work retirement makes
finalizer readiness permanently true. Each predicate is evaluated from the old and new
values of each modifying RMW; one RMW necessarily crosses each threshold.
The winning RMW leaves the anchor available to the reserved service even
if its notification is delayed. Each service claim sets a distinct bit
using an unconditional RMW after observing readiness, so concurrent
retirement or a duplicate claimant cannot make the winning claim fail.
The resulting phases are active, sealed with publishers outstanding,
draining, finalizer elected, and detached delivery.

Release/acquire RMWs order publisher and work retirement, cleanup and
election on the same word. Draining observes the accepted publishers'
preceding writes; finalizer claim observes those writes plus work and
cleanup writes. Consumers still acquire the queue's own publication when
taking live entries. There is no operation-control lock held during
external callback delivery.

## Generic stop callback retirement

The private `callback_retirement_service<Bytes, Alignment>` implements the
generic path in specification §§2.2 and 7. A service allocates its fixed slot
array and starts one dedicated lane at construction. The runtime configures
the number of outstanding registrations and the maximum callback size and
alignment. Registration types that do not fit are rejected at compile time.
The slots belong to the service, independently of public operation storage.
Each operation control using this path supplies one drain ticket for one
generic registration.

1. Call `try_reserve` **before** constructing any generic external callback
   or accepting the operation. It makes at most one claim attempt per slot
   and returns an empty result if it reserves none. Map that result to the
   operation's declared resource error without registering a callback.
   Abandoning an unused reservation returns its slot.
2. With the stop-visible fields and lifetime owners initialized, use
   `register_callback` to construct the token's callback directly in stable
   storage. The notification thunk may run inline or on the stop caller.
   Its target must only publish bounded internal stop state and wake the
   owner. Generic registration can wait or throw according to the token;
   use a setup context that permits that, or prove registration separately
   for the selected adapter. A failed constructor leaves the reservation
   unused. Retain the reserved slot after a successful registration,
   including when subsequent publication or acceptance fails.
3. On either terminal or rejection paths, seal the operation, acquire its
   `drain_ref` and finish the other drain/cleanup work. Move the ticket into
   `retire`. This consumes the reservation, publishes the destructor and
   acknowledgement to the dedicated lane, and signals it. The protected
   caller performs no callback destruction, allocation, or wait. Dropping
   a still-registered reservation is a contract error.
4. The service destroys the registration, which may wait for a stop caller
   on another thread. Only after the destructor returns does it return the
   slot and acknowledge cleanup via `drain_ref::complete`. The finalizer
   uses the existing reserved `progress::finalizer` path. It cannot deliver
   until the acknowledgement and any remaining counted work have retired.
   This also gates execution quiescence. The service never calls a receiver.

The service publishes with a release slot store and a coalescing atomic
wake. Acquire loads on the lane observe the initialized registration and
ticket. The normal control protocol publishes destruction and cleanup writes
to the finalizer. A pending retirement consumes its preowned slot, with no
application queue entry, management worker, or fallback allocation. The one
lane can remain blocked in a destructor; this can delay other retirement
acknowledgements but never requires a protected owner to wait.

Keep the callback context, borrowed token state and operation control
valid through the acknowledgement. An inplace source has no automatic
lifetime extension; concurrent callers of `request_stop` must also retain
the source until their own calls return, independently of receiver delivery.
Before the acknowledgement makes the finalizer eligible, the drain ticket
relinquishes its reference and the control snapshots its notification.
After the readiness transition, the notification tail uses only the
detached function and its independently-lived context. Keep that context
alive through notification tails, and keep the service alive through all
submitter tails. Once reservations
and acknowledgements are drained and callers are quiescent, destroy the
service on a management/setup thread that can join the lane. Service
destruction is potentially blocking and must not run on a protected owner.

This path provides no nonblocking guarantee for the generic callback
destructor itself. Ordinary generic composition can use the token's
normal synchronization; a certified internal adapter can use its own
bounded retirement protocol instead.
