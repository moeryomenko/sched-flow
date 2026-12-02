# Socket service

The installed endpoint and datagram value types are described in the
[I/O reference](io.md). The Linux socket service implements ordinary,
one-shot operations on the private `sched-flow-linux-net` target when
`SCHED_FLOW_BUILD_URING=ON`. See `src/net/sockets.hpp` for the owner-side
interface. The provider target and its header are private build interfaces;
`<sched-flow/net.hpp>` and the `io` component supply the portable values.

## Setup and ownership

- Construct `socket_service` on the ring owner before startup. It shares the
  ring with the file service, with a separate bounded socket request account.
  Startup rejects a CQ too small for the sum of those accounts and the wake
  traffic. The socket account keeps a native credit available for each idle
  receive, send or setup class. Socket calls require the owner thread; a
  runtime can publish through the ring mailbox to that thread.
- `make_tcp_socket`, `make_udp_socket`, `bind`, `listen`, `local_endpoint`
  and `adopt_stream` are synchronous management calls outside ring turns.
  They can enter the kernel; handle creation and accept preparation can
  allocate. `adopt_stream` accepts a connected ordinary stream descriptor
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
  lane. Premature EOF reports `no_message_available` (unexpected EOF);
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

## Cancellation and close

Readiness-related `EAGAIN` retires the transfer SQE and uses an ordinary
poll before retrying. The logical lane and original deadline remain in
force. `cancel` records a stop on the owner. A requested stop before any
native commitment delivers `stopped`; deadline expiry reports a typed
error. After commitment, any cancel CQE and target CQE retire independently
before delivery or buffer release. A valid final target success still wins;
an incomplete transfer reports its confirmed prefix and stop reason.

`close` seals the handle to useful work and requests stop on outstanding
operations. It closes the descriptor only after retirement and never
retries a numeric descriptor. An optional close waiter observes the final
result; one pending waiter per resource is supported. A private handle
whose last reference is dropped has no observable close error.

The focused local test uses process-owned IPv4 loopback endpoints and Unix
socket pairs. CTest invokes the development ring probe. An exact provisioned
host can run `sched-flow-net-test pinned RELEASE BUILD` with its approved
kernel and liburing tuple. Local evidence does not establish exact profile
certification.
