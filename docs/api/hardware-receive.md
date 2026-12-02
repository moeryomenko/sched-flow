# Hardware zero-copy TCP receive

The optional installed `sched_flow::linux_uring` target exposes a dedicated
`sched_flow::net::hardware_receive_service` in
`<sched-flow/linux_uring/net.hpp>`. Construct a service, implement
`hardware_receive_deployment` for the deployment, and call
`service.attach(fd, config, deployment)`. This is a separate NET entry point
for one connected TCP socket on one authorized receive queue. Ordinary
`linux_uring_context` startup, `receive_some`, `receive_exactly`, and the
[ordinary receive streams](net.md) keep their existing behavior.

## Select and authorize a queue

Set `hardware_receive_config::enable = true`, supply both interface name and
index and an explicit RX queue index (zero is valid). Match `nic`, `driver`,
and `firmware` to the live ethtool bus, driver, and firmware strings. When
pinning the kernel, supply both `uname` release and version (`kernel_build`);
otherwise omit both. An interface must report its RX queue count and all
three identity strings. Attach checks that the socket is connected IPv4 or
IPv6 TCP, is bound to the named interface (`SO_BINDTOIFINDEX`), and belongs
to the current network namespace. The socket must have `FD_CLOEXEC`. Use an
exclusive process descriptor, without aliases, concurrent operations, or
unrelated outstanding I/O. Attach consumes the descriptor only on success;
the service owns it until close and provides no send or descriptor-export
interface. A service accepts one attach attempt, even if it fails.

Implement both deployment callbacks and pass a dedicated shared deployment
object for that attempt. The service calls `authorize(identity)` with the
live identities, including both kernel strings, the namespace cookie, and
the socket cookie. A positive result grants use of that exact tuple and
attests that the configuration is stable and exclusive for this attempt.
The deployment must already have established the required privileges,
queue and steering setup (including header/data split and RSS isolation),
and safe operation with the exact finite `RECV_ZC` byte-cap and CQE32
completion protocol on that kernel. It must prevent incompatible traffic or
incompatible queue changes, including payload already queued on a copy
path. See the [kernel ZC Rx reference][zcrx]. The service checks the live
identity again after authorization and before registration. It does not
configure the network, steer flows, or authorize a queue on its own.

Attach also checks the dedicated ring's setup, completion capacity,
no-drop feature, and receive and cancel opcodes. It registers real device
backing using a separate CQE32 ring. Authorization, successful registration,
and completion delivery do not establish that a slice was DMA-written:
the kernel can copy on some paths. Hardware qualification requires a
separate run with traceable DMA placement, copy exclusion, refill and release
evidence for the specific deployment.

## Drive receive and close

Construction allocates bookkeeping and can throw. The service is
thread-affine: attach, poll, close, and destruction must be on the
constructing thread. Keep configuration string views valid throughout
`attach`. The service retains the deployment while release observation
is pending. Callbacks run synchronously on the owner thread, must not
throw or reenter the service, and receive string views valid only for
the duration of the call. Do not fork with a live service or lease. All
participating threads must share the same process file descriptor table.

`poll()` advances native work and returns one completion at most. A nonempty
`event::chunk` leases the exact immutable subspan. A move-only lease may be
moved to another thread and may outlive the service; synchronize use of the
same lease object. Views from `lease::bytes()` stay valid only while the
lease owning the slice remains alive. An empty chunk with `eof == false`
means pending; with `eof == true` it means end-of-stream. Each positive
completion retains its own fragment credit, including when several slices
share a hardware chunk. Destroying a lease allows its exact refill to be
published on a subsequent owner poll. Attach and poll report errors through
`std::expected` and `std::error_code`. Attach reports `EACCES` for missing
or denied authorization on a supported build, `ESTALE` for a changed or
mismatched identity, and `EXDEV` for a socket bound elsewhere. A terminal
receive error seals the service. No request or data is replayed through
another backend.

The service has one active finite receive covering at most 1024 bytes with
2048 CQE32 slots and 2048 fragment records. It uses 1024 backing pages
(host base page size from 4 KiB to 64 KiB), 1024 refill entries, and at
most 32 refill publications per poll. A poll
does not intentionally wait for a packet or allocate memory; kernel
entries may still run work. Attach and close make synchronous system calls.
Neither they nor deployment callbacks carry a wall-clock bound.

`try_close()` seals admission and delivery; subsequent `poll()` calls
return `ENOTCONN`. While a lease is held, `try_close()` returns `false`
without canceling the receive, closing the socket or ring, or calling the
release observer. Keeping the ring open preserves the kernel references
that keep leased bytes out of the refill path. Returning a lease during
close clears its application hold; it does not publish a refill.

Once all leases are gone, `try_close()` attempts cancellation and observes
available terminal events within the finite budget. It discards unread
payloads without creating leases or publishing refills. Missing or
malformed events do not prolong this step. After closing the dedicated
ring and socket, or after a failed registration attempt, the service
calls `device_released(identity)` on the owner thread. Return `true` only
with independent
evidence that the registration attempt no longer owns either mapping: the
queue is stopped for that attempt, the old pool and its descriptors are
retired, DMA is unmapped, and all outstanding refill and kernel registration
references are gone. If final CQEs were unavailable, the evidence must also
cover asynchronous teardown of any remaining requests.
Neither a CQE, an advanced refill head, nor ring exit establishes this.
When an error cannot be shown to have had no effects, apply the same
release check as for a successful registration. The exact status of a
failed attach does not authorize backing reuse.

To reclaim the reservation, return the leases and retry `try_close()` on
the owner until it succeeds, including after failed attach. The destructor
attempts the same close once. If a reader still holds a lease, the shared
state keeps the ring, the socket, the deployment object, and both mappings
alive. Once the last lease is released, its thread may synchronously close
the ring and socket. This path submits no work, drives no completions,
and does not call the deployment callbacks. With no owner to verify
release, it permanently quarantines both mappings. Destruction also
quarantines the mappings if the owner closed the ring but could not
confirm release.

The process permits at most four reservations, including services retained
by leases and quarantined mappings. Each reservation can retain at most
one ring and one socket, even after service destruction. A full reservation
budget fails with `ENOSPC`. The deployment is responsible for making
device teardown observable, including during process shutdown.

## Query build availability

`sched_flow::io::linux_uring::hardware_receive_support(config)` in
`<sched-flow/linux_uring.hpp>` is a synchronous, reentrant, nonblocking,
nonthrowing query. It does not allocate, retain the input, inspect the host,
open a device, or select a backend. Keep the borrowed config strings valid
during the call.

| Result | Meaning |
|---|---|
| `disabled` | The caller left the profile off. |
| `invalid_configuration` | The request omitted a required identity or used an invalid interface/queue index. |
| `interface_unavailable` | The build lacks the required ZCRX interface. |
| `unqualified` | The build can attempt explicit activation; the query establishes no live support or qualification. |

The installed manifest's `hardware_zero_copy_receive.enabled` is `false`
because the profile is off by default. `build_interface` indicates whether
attach can attempt activation; if false, enabled requests fail without
accessing the socket or device.

[zcrx]: https://docs.kernel.org/networking/iou-zcrx.html
