# Socket service

Include `<sched-flow/linux_uring/net.hpp>` for the ordinary Linux socket
senders. Request the `linux_uring` component and link `sched_flow::linux_uring`
from a package built with `SCHED_FLOW_BUILD_URING=ON`. For portable endpoint
and datagram values alone, use `<sched-flow/net.hpp>` and the
[`io` component](io.md).

```cmake
find_package(sched-flow CONFIG REQUIRED COMPONENTS linux_uring)
target_link_libraries(app PRIVATE sched_flow::linux_uring)
```

### Consumer entry

`sched_flow::net::linux_uring_context::start_with_capabilities()` checks the
linked liburing version and mandatory ring capabilities, including ordinary
provided-buffer registration. `start(release, build)` additionally checks both strings
against the running kernel. `start_development_probe()` remains an explicit
probe entry point. Startup
returns an owning context or `std::error_code` and can allocate and start
the socket management and stop-callback retirement threads. Startup never
selects another backend.

Obtain move-only handles by starting the context's
`make_tcp_socket(address_family)`, `make_udp_socket(address_family)`, or
`listen(endpoint, backlog)` senders and driving the context to a
`socket_handle` completion. Use the `bind` sender for an explicit local
address, such as a UDP receiver bound to a port selected by the kernel,
and the `local_endpoint` sender to read that address. `bind` has empty
value completion; `local_endpoint` returns one `endpoint`. Constructing
handle-creation senders or connecting senders to receivers can allocate.
Starting a sender never waits for a management syscall.

`connect`, `accept`, `receive_some`, `receive_exactly`, `send_some`, `send_all`,
`send_owned`, `receive_from`, `send_to`, `shutdown_send`, and `close` are lazy
senders. The factory copies the endpoint and options; connecting to a
receiver can allocate stable operation storage. Start once and retain the
operation through a terminal completion. `run_one(latest_wake)` drives the
owner and uses the given monotonic time to cap its wait for the next event;
use `clock::now()` for a nonparking turn. An I/O sender can start remotely
through bounded publication; an unavailable publication completes with
`io_error` and no effect. `close` can also start remotely, using its reserved
waiter and the resource's cleanup path instead of ordinary publication.
Successful I/O completion is on the owner; an error before owner acceptance
can complete on the starting thread. A close of an already retired handle
can complete inline on the starting thread, including after owner exit.

Setup and I/O senders report `io_error` and support the receiver environment's stop token,
except `close`, which only has value and error channels. Successful
`connect`, `shutdown_send`, and `close` have no value arguments; `accept`
has one `accepted_socket`, `receive_from` has one `datagram_result`, and
ordinary stream transfers have one `io::transfer_result`.
`socket_options::deadline` is an absolute steady-clock time. No completion
scheduler is advertised.

Use the context's starting thread for driving and teardown. Keep the
context alive and synchronize its destruction with all remote starts.
`try_close()` seals new submissions and requests cleanup of live handles.
Keep driving with `run_one` until `try_close()` returns true. Idle context
destruction retires remaining idle handles and its wake request. Moving
or destroying a handle requires synchronization with accesses
to that handle; each connected operation retains the resource independently.

### Receive and accept streams

- `open_receive_stream(socket[, options])` claims an idle receive lane of an
  established TCP socket and produces a `receive_stream`. The send lane remains
  available. `open_accept_stream(listener[, options])` claims an idle accept
  lane and produces an `accept_stream`. Raw receive or raw accept on a claimed
  lane reports `std::errc::device_or_resource_busy`.
- `next(stream[, options])` produces `std::optional<received_chunk>` or
  `std::optional<accepted_socket>`, respectively. An empty optional means clean
  end or explicit close. An attached consumer waits for its own data, end,
  error or stop decision; a second concurrent attachment reports busy.
  Stopping or timing out a consumer before delivery detaches it. The stream
  continues to own its request and queued results. Deadline expiry reports
  `std::errc::timed_out` with `stop_reason::deadline`.
- `received_chunk` owns one immutable slice in each receive backend.
  `bytes()` borrows the exact completed range while a chunk copy is alive.
  Copies retain the same slice and can be dropped on any thread, including
  after context teardown. Synchronize modification and access to the same
  chunk object; different copies can be read or dropped concurrently.
- The stream delivers queued items in order before a stored error or EOF.
  Once drained, further consumers observe the same terminal condition.
  `close(stream)` discards undelivered results and joins safe closure of the
  underlying descriptor. It has no stopped channel. Already delivered
  accepted sockets and chunks remain independently owned. As with raw socket
  close, retirement of an independent consumer callback can finish later.

The factories only capture their arguments. Connecting a sender can allocate
stable operation state and reserve close or accept capacity. Starting a sender
does not wait for native credits. Stream operations can start remotely under
the context and handle lifetime rules above. Streams stay owned by the context
until explicit close or teardown; dropping a stream handle does not reopen a
raw lane.

The provider caps live streams at eight per context. The default queues at most two
completed results per stream. Receive streams share eight 4 KiB
provided-buffer entries; an exhausted pool pauses receives until a chunk
lease returns. Each one-shot accept has an event slot and a preallocated
accepted-resource and cleanup record. Open supplies the first accept credit;
an attached `next` can supply a subsequent credit when the stream has room.
The receive path validates selected-buffer CQE metadata even on EOF and
error, and reuses an ID only after the target, any cancellation acknowledgement,
and all leases of the previous publication retire.

### Direct multishot TCP accept

`linux_uring_context::start_direct_accept_with_capabilities()` opts in.
`start_direct_accept(release, build)` additionally checks the running kernel's
identity. Both check liburing, the fixed-file setup and required opcodes,
and run an accept, cancellation,
promotion and direct-close probe on the actual ring using process-owned
loopback peers. Startup returns an error if those checks fail. Ordinary and
development startup leave this profile disabled.

`accept_direct(listener[, options])` is a lazy sender producing one
`direct_accept_result`. The context can run one batch at a time across its
listeners. It reserves two socket controls before admitting a batch and
does not recycle either fixed-file slot until the multishot target final and
any separate cancel acknowledgement have arrived. The first shot initiates
cancellation; a second shot may arrive before the target retires.
Each installed slot is promoted to an ordinary nonblocking CLOEXEC socket,
then closed through the direct-slot close operation before the range can be
reused. The result holds one or two independently owned sockets in CQE
order. Only the first `size` entries are valid. Each `direct_accepted_socket`
has an explicitly empty `peer`; the batch does not ask the kernel to write
to shared peer-address storage.

`tail_error` reports a native error after a partial result. In particular,
the fixed range can fill before cancellation takes effect and the kernel can
return `ENFILE`; the caller must not assume later connections were untouched.
An error with no promoted socket uses `set_error`. Pre-commit stop uses
`set_stopped`; pre-commit deadline has no I/O effect. A valid partial result
survives stop after commitment. An incomplete committed cancellation reports
an error with unknown effects. The batch is never retried as ordinary
`accept`.

The batch participates in the listener's ordinary accept lane and is
unavailable while `open_accept_stream` owns that lane. `accept` and
`open_accept_stream` keep their one-shot peer-address behavior, even on a
direct-enabled context. Closing the listener drains its batch and leaves
delivered sockets independently usable. Context shutdown closes all sockets
and retains the same close tombstones as the ordinary API. The owner-thread,
operation-state lifetime, stop and context driving requirements below also
apply to this sender. Connection allocates the reserved socket controls and
can throw; completion and fixed-slot retirement do not allocate them.

### Experimental TCP multishot receive

`linux_uring_context::start_development_receive_probe(profile)` accepts a
`receive_profile` of `one_shot`, `multishot`, or `incremental_multishot`.
It has the same lifetime and threading rules as `start_development_probe()`.
On the owner thread, `receive_stream_profile()` reports the selected backend
for all new TCP receive streams in that context. Pinned startup, default
development startup, and zero-copy-send startup select `one_shot`.
Hardware zero-copy receive has a separate [readiness query](hardware-receive.md)
and remains unavailable through this context.

The optional startup runs real TCP loopback receives on a temporary ring.
It checks selected-buffer flags and `ENOBUFS` as well as payload delivery.
Incremental mode also requires installed liburing headers that define
`IOU_PBUF_RING_INC` and `IORING_CQE_F_BUF_MORE`, successful registration,
and native continuation on the same buffer. If the probe fails or the
requested main ring or its buffer groups cannot be provisioned, startup
selects one-shot before accepting any application operation. No possibly
effectful receive is replayed through another backend.

Multishot uses ordinary TCP `IORING_OP_RECV` with null address, zero length,
`IOSQE_BUFFER_SELECT`, and `IORING_RECV_MULTISHOT`. It excludes `MSG_WAITALL`,
`IOSQE_ASYNC`, receive bundles, UDP, and multishot `recvmsg`. Each request
can select only its singleton group's publication. `F_MORE` governs the
request, including a positive final CQE that still delivers bytes. `-ENOBUFS`
after consuming the group's offer retires the request and waits for
another available publication. No rearm precedes target retirement and
any cancellation acknowledgement.

Ordinary multishot uses the default eight 4 KiB entries and at most two
queued results per stream. Incremental multishot offers a 64-byte range per
entry and permits four positive fragments per publication, including queued
and delivered fragments. The allowance is not replenished by returning a
chunk. The ring sizes its CQ for the byte-granularity burst and separate
final, cancel and wake CQEs. On the fifth positive CQE the provider records
`std::errc::no_buffer_space` with unknown effects, retires the request and
closes the socket. Previously queued slices precede the sticky error and
delivered slices remain valid. The provider continues advancing the private
cursor until retirement without creating slices beyond the reservation.

`F_BUF_MORE` independently retains kernel access to the still-offered remainder
of a selected buffer. A slice grants access only to its exact returned range;
vector reads must respect that bound. After target and cancel retirement, a
still-offered incremental group is unregistered to establish native release.
No new publication reuses its ID until all old slice leases also retire.

Development tests exercise positive final and exhaustion CQEs on ordinary
process-owned TCP loopback, and the installed API exercises fragment
exhaustion, cancellation, and retained leases. Ordinary startup uses one-shot
receive. The experimental receive and SEND_ZC profiles require
separate qualification and explicit development probes.

### Provider implementation

- Construct `socket_service` on the ring owner before startup. It shares the
  ring with the file service, with a separate bounded socket request account.
  Startup rejects a CQ too small for the sum of those accounts and the wake
  traffic. The socket account keeps a native credit available for each idle
  receive, send or setup class. Socket calls require the owner thread; a
  runtime can publish through the ring mailbox to that thread.
- Socket creation (`socket`), endpoint setup (`bind`, `listen`), local
  metadata (`getsockname`), and the post-readiness connect status query
  (`getsockopt(SO_ERROR)`) execute on a bounded management worker. These
  syscalls can allocate or take kernel/protocol locks independently of
  `SOCK_NONBLOCK`. Descriptor adoption also runs its `getsockopt`,
  `fcntl(F_GET*)` and `getpeername` validation there. Each pending operation
  occupies a bounded logical record; at most one management syscall
  sequence is in flight. Its record and any referenced descriptor remain
  live until the worker returns; native I/O can continue concurrently.
  `adopt_stream` accepts a connected ordinary stream descriptor
  with nonblocking and close-on-exec flags set and linger disabled. The
  caller transfers ownership only on success and must exclude external
  aliases and operations. Listener and accepted descriptors are nonblocking
  and close-on-exec.
- Handles are move-only. An operation captures the control, endpoint and
  deadline before posting. Payload spans borrow storage through completion.
  `send_owned` consumes an immutable memory lease and retains it through
  safe send-some completion. Retain an independent slice if a later send
  needs an unsent suffix. Last-handle cleanup closes the descriptor after
  any operations that still own the control have retired.

## Operations and completion

`post` either returns a request identity or rejects with `io_error` and no
native effect. It does not allocate or wait for space. The recorded
completion function is `noexcept` and receives the operation's declared
result on the owner. It must not reenter the ring loop or destroy its
service. Retain its context until delivery.

- `connect` establishes a created socket or closes it on committed failure.
  A stopped connect that never committed leaves the socket created.
  `accept` reserves both a resource control and cleanup before requesting a
  descriptor. A success owns the live connection and includes the peer
  endpoint. A descriptor with unusable metadata is closed before reporting
  the error. An adopted connection has ownership independent of its listener.
- `receive_some` and `send_some` may complete with a positive short count.
  Only zero from a positive-capacity stream receive means EOF. An empty
  stream operation succeeds with zero bytes and no EOF. `receive_exactly`
  and `send_all` advance across confirmed suffixes in one FIFO direction
  lane. Premature EOF reports `io::file_errc::unexpected_eof` through the
  shared I/O error category and preserves the aggregate confirmed prefix;
  nonempty zero-progress send reports `io_error` with `std::errc::io_error`.
  Sends use `MSG_NOSIGNAL`. A successful send means bytes were accepted
  locally.
- `shutdown_send` enters the send queue after earlier accepted sends. It
  seals later nonempty sends while queued and after native commitment.
  A shutdown stopped before any commitment removes that seal. The receive
  lane stays usable throughout.
- `claim_receive_lane` requires a quiescent receive lane and lets a stream
  implementation post `receive_some` through its move-only claim.
  Raw receive reports a busy error after the claim. Dropping the claim
  leaves raw receive sealed through socket close.
- `send_to` sends one datagram, including an empty payload. The configured
  datagram bound is checked before acceptance; oversized sends rejected by
  the kernel retain the native error. `receive_from` consumes one datagram,
  returning its copied byte count, original Linux datagram length,
  truncation flag and peer. A zero-byte datagram is a message.

## Experimental TCP zero-copy send

`linux_uring_context::start_development_zero_copy_probe()` uses the same
ownership, threading, allocation and startup error contract as
`start_development_probe()`. It requests an additional local opcode and
completion-capacity check. Call `zero_copy_send_enabled()` on the owner
thread to see whether that context enabled the experiment. A true result
reports startup selection only: it neither qualifies the kernel profile
nor proves that the kernel avoided copying. The other startup entries leave
zero-copy send disabled.

Use `socket_options::prefer_zero_copy_send` to opt in on `send_some`,
`send_all`, or `send_owned` for nonempty payloads on TCP sockets created
or accepted by the context. Select this preference only for payloads that
can stay immutable until completion and a workload measured with the
intended profile. There is no built-in size threshold. Owned sends keep
their lease through native memory retirement and retain the existing
send-some contract. If the optional capability is unavailable or the send
is ineligible, the provider chooses copied sends before commitment. A
committed `SEND_ZC` error does not trigger a replay via copied send.

The profile uses `IORING_OP_SEND_ZC` for ordinary, nonfixed TCP sockets
and unregistered payloads, with `MSG_DONTWAIT | MSG_NOSIGNAL` and no
zero-copy modifier flags. Each committed request reserves a slot in a
separate eight-record account (up to 64 KiB offered per record) until its
ordinary result without `F_MORE`, or until the `F_NOTIF` CQE promised by
`F_MORE`. This applies to errors as well as successes. Notifications
release memory obligations and do not
contribute bytes. When this account is full, an eligible suffix or send
waits without occupying a native execution credit. One logical `send_all`
may hold several notification slots as its suffixes advance.

Later queued sends and send-side shutdown may start once an earlier send
has reached its terminal transfer result, even if its notifications are
pending. Committed send callbacks still deliver in queue order. Public
completion and socket close wait for the applicable target, cancel and
memory-release events; stopping an incomplete send drains pending
notifications for every committed suffix. A cancel CQE does not release
any of them.

The development loopback test confirms local opcode execution, byte order,
and owning lease return; the deterministic model exercises event orders
that a loopback run need not produce. Exact qualification would require
separate evidence for a named kernel release/build, liburing pairing, socket
and SQE flags, including short sends, errors with `F_MORE`, cancellation
and close interleaved with outstanding notifications, and CQ/notification
pressure. The baseline provisioning test, opcode probe, and development
loopback are not substitutes for that evidence.

## Experimental TCP bundles

`linux_uring_context::start_development_bundle_probe()` requests bundles
for an ordinary Linux ring. It follows the ownership, threading, allocation
and error contract of `start_development_probe()`.
`start_bundle()` explicitly requests segmented bundles and reports an error
when the profile is unavailable. The existing
`start_bundle_qualification_probe(release, build)` additionally checks the
running kernel against the caller's pin. Both follow the same ownership,
threading and allocation rules as `start_with_capabilities()`.
The experiment requires
build-time bundle interfaces, the SEND and RECV opcodes, the kernel bundle
feature bit, and extra CQ capacity for send continuations. Check selection
with `bundles_enabled()` on the owner thread. Ordinary startup and other
development startups leave bundles disabled. Qualification requires
separate evidence.

- `open_receive_stream` on an enabled context uses bounded one-shot TCP
  receive bundles. Each of the eight shared groups has two 4 KiB ordinary
  entries. One receive can retire at most two entries in publication order,
  even across ring wrap. `next` still returns one immutable `received_chunk`
  at a time: a scatter completion queues the slices in order, and the final
  slice exposes only the completed range. The existing detach, EOF, close,
  and independent lease lifetime rules apply. When bundles are unavailable,
  the stream uses its ordinary single-entry backend.
- `send_bundle(socket, leases[, options])` copies one to four nonempty
  `memory::const_buffer_lease` values, each at most 64 KiB, from the caller's
  span when the sender is made. The span can then be discarded. Keep the
  referenced bytes immutable while leased, including while any returned
  suffix leases are alive. The sender follows the same thread, connection,
  deadline and stop contract as the other TCP senders. A disabled context
  reports `std::errc::operation_not_supported` without sending. Invalid
  input and `prefer_zero_copy_send` are rejected before commitment.
- One frozen, socket-exclusive send batch per context is admitted at a time.
  The batch takes its place in the TCP send lane. The owner registers its
  bounded group and keeps the inputs through all target CQEs and any cancel
  acknowledgement; it then unregisters the group before delivery. The
  kernel buffer group calls can allocate or take kernel locks. No entries
  are appended after publication or retried on another backend. An
  unexpected CQE or loss of the retirement path is a provider integrity
  failure. SEND uses `MSG_DONTWAIT | MSG_NOSIGNAL` and can complete with a
  short prefix or report would-block without a userspace retry.
- The segmented profile exposes the same logical send contract over a bounded
  segmented publication. It publishes views into the original leases:
  no more than 128 physical entries per lease or 512 per batch. For a lease
  of length `n`, each segment other than the last has length
  `max(32, ceil(n / 128))`. The last is clipped to the lease boundary.
  The profile reserves up to 511 additional CQ entries for a single active
  batch, since a positive continuation retires at least one entry and
  must leave at least one for the final event. The development probe
  keeps one physical entry per lease and reserves three extra CQ entries.
- `send_bundle_result::bytes` is the confirmed prefix of the concatenation
  in bytes. Its first `unsent_count` `unsent` leases own the remaining ranges
  in order, starting at the first unsent byte of a partial entry. A complete
  send leaves `unsent_count` zero. Copies of the result retain the same
  immutable ranges; synchronize access to an object being modified or
  destroyed. The provider does not send the suffix automatically. Maintain
  application-level ordering if resubmitting a known suffix; later sends
  already queued on that socket can proceed after the batch retires.
  A committed native error reports `io_error` with the confirmed prefix
  and possibly unknown effects, without publishing a retryable suffix.

The development loopback test records actual target flags and results.
The model additionally exercises continuation/final validation and suffix
ownership using deterministic short-send events. Production enablement
requires exact-version evidence for the selected event and retirement
grammar. `sched-flow-net-public-test pinned-bundle RELEASE BUILD` drives the
named qualification probe; it also runs as a relocated installed consumer.
The installed consumer checks real SEND continuation and final CQEs, the
confirmed concatenation, and a short final SEND with retained suffixes.
On the A3 kernel build, the separate raw test shows the continuation
boundary: 256 one-byte entries complete in one CQE; 257 yield a 256-byte
`F_MORE` result and a one-byte final. A short send under backpressure can
remove more physical entries from the kernel group than its CQE confirms
as bytes. Retirement checks that removal stays within the frozen table;
the logical suffix is computed from confirmed bytes only.

## Cancellation and close

For ordinary transfers, readiness-related `EAGAIN` retires the transfer
SQE and uses an ordinary poll before retrying. The logical lane and
original deadline remain in force. `cancel` records a stop on the owner.
A requested stop before any native commitment delivers `stopped`; deadline
expiry reports a typed
error. After commitment, any cancel CQE and target CQE retire independently
before delivery or buffer release. A valid final target success still wins;
an incomplete transfer reports its confirmed prefix and stop reason.

`close` reserves one waiter and its delivery at `connect`. The context has
16 close waiter slots shared across its resources, including connected
operations that have yet to start. Exhaustion throws `std::system_error`
with `std::errc::no_buffer_space` at connection and establishes no cleanup.
Destroying an unstarted operation or delivering a started waiter returns
the slot.

On `start`, close masks external stop and establishes or joins the
resource's single irrevocable cleanup. The first request seals useful
work. The owner retires target, cancel, and management records, then
closes the non-lingering descriptor once. All waiters observe the same
result; later waiters observe the cached result. The provider never retries
a numeric descriptor. This is a native resource and buffer-access barrier;
it imposes no order on independent public receiver callbacks. For example,
an operation may still be retiring its stop callback when close completes.
Keep borrowed buffers and operation states until their own terminal
completion. Dropping the last handle has no observable close error.

The focused local tests use process-owned IPv4 loopback endpoints and Unix
socket pairs. CTest invokes the development ring probe, including the
installed and relocated stream consumer. An exact provisioned
host can run `sched-flow-net-test pinned RELEASE BUILD` for native socket
checks and `net-consumer pinned RELEASE BUILD` from the external NET consumer
build for the public sender checks, using its approved kernel and liburing
tuple. Local development evidence does not establish exact profile certification.
