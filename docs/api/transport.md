# Transport services

Build the Linux provider with `-DSCHED_FLOW_ENABLE_TRANSPORT=ON`. Use
`find_package(sched-flow CONFIG REQUIRED COMPONENTS transport)`, link
`sched_flow::transport`, and include `<sched-flow/transport.hpp>`. The target
uses the portable NET endpoint and I/O lease types. Its connections own Linux
nonblocking sockets; they do not depend on an io_uring context or the managed
runtime.

The provider uses installed [OpenSSL](https://openssl-library.org/)
(Apache-2.0, 3.0 or newer) and [c-ares](https://c-ares.org/) (MIT,
1.34.9 or newer). The build does not download either dependency. The
installed package matches their build versions exactly and records those
versions in `features.json`. A core-only consumer can use the installation
without either provider. Transport provides no exception-free build profile.

## Preparation and progress

`preconnection::make(preconnection_config)` takes an owning snapshot of the
remote selectors, property requests, security settings and limits. A selector
contains either an IPv4/IPv6 `net::endpoint` or a `host_service` DNS name
and numeric TCP port. Ports must be nonzero. An optional Linux interface
name is a binding requirement on that attempt: if it cannot be applied, the
attempt fails. DNS names are normalized to lower case without a trailing
dot; duplicate selectors or property names are rejected. `nameserver`
overrides the c-ares servers with one numeric endpoint and disables hosts-file
lookup for that operation. DNS search suffixes and host aliases are disabled.

`preconnection::resolve()` creates a `resolution` with a separate `poll()`
operation; it yields a vector of distinct eligible endpoints. Calling
`initiate()` creates an `establishment` and resolves independently. It can
start numeric attempts while DNS queries are pending. It starts the
highest-ranked available candidates first (list or resolver order breaks a
tie). Connection selection is first observed fully handshaken success, with
ranked launch order as the tie-break for successes observed in one poll.
Failures free their slot and do not win. The selected connection is delivered
only after other sockets and outstanding resolver callbacks have been
retired. The operation never accepts application data for replay to a loser
or another candidate.

`race_limits` caps the number of eligible candidates retained (1–64), the
number of sockets attempted, the number of simultaneous attempts, and the
entire resolve/connect/handshake duration (positive, at most 24 hours).
The defaults are 16 candidates, 16 attempts, 4 concurrent attempts and
10 seconds. Attempts are bounded by candidates; concurrency is bounded by
attempts. A resolver stops gathering endpoints at the candidate cap.
`operation_options::deadline` is a `steady_clock` time point. The earlier of
the configured timeout or the supplied deadline applies. The operation
checks the supplied `inplace_stop_token` when driven; its source must
outlive the operation. Stop takes precedence when both stop and expiry are
already observable.

`listener::listen(listener_config)` binds and listens with the configured
backlog; port zero requests a kernel-selected port, returned by
`local_endpoint()`. `accept()` creates a separate establishment that performs
one accept and handshake, with a default 10-second bound that an explicit
deadline can shorten. At most one accept can be pending. Destroying the
listener retires its own reference; a pending accept retains the socket until
it finishes or is destroyed.

`result<T>` reports a value or a typed `error`; `progress<T>` additionally
uses an empty optional to indicate **pending**. A terminal result is
delivered once. Polls do not wait for network readiness; the caller must
drive each pending operation and its timers. Setup may allocate and read
provider or certificate files. Establishment may allocate provider and
connection state. There is no background Sched-Flow thread or native I/O
completion left behind when an operation is destroyed. `resolution`,
`establishment`, `listener` and `connection` are move-only and single-owner.
Serialize calls on each object and on a listener and its pending accept.
Independent operations from the same immutable `preconnection` can be
driven separately. For `connection::properties()`, keep the connection live
and do not call it on a moved-from object.

## Security and properties

`security_options` defaults to authenticated TLS 1.2 or newer. An initiator
verifies both the certificate chain and its peer identity. A DNS selector
uses that DNS name for SNI and SAN verification; a numeric selector uses
the IP SAN. `peer_identity` can explicitly bind all attempts to one DNS
name or IP address. Common-name fallback and partial-label wildcards are
disabled. The listener requires its own certificate/key and verifies client
certificates against its trust store. Configure a listener `peer_identity`
to restrict the peer to a specific SAN; otherwise any valid client
certificate from that store is eligible. `trust_file` selects an explicit
PEM CA bundle; an empty path uses the OpenSSL default trust paths.
`certificate_file` and `private_key_file` are a PEM chain and unencrypted PEM
key, loaded when establishing or listening. TLS completion is local to each
endpoint; a successful initiator handshake is not acknowledgement that the
listener accepted its client certificate or processed any message.

Plaintext requires explicit `security_mode::plaintext` and no TLS settings.
TLS verification failure never changes the configured security mode.
Opportunistic security, TLS early data and rendezvous are unavailable.
`query_capabilities()` reports implemented modes; `rendezvous()` returns
`errc::unsupported`. Session caching, tickets, renegotiation and early data
are disabled. A `send_options::early_data` request without both
`permit_replay` and `application_allows_replay` reports `replay_forbidden`.
With both permissions it reports `unsupported`; it is never converted to an
ordinary send.

Properties use the names `tls`, `authenticated`, `reliable`, `ipv4`,
`ipv6`, `early-data` and `rendezvous`. `require` and `prohibit` filter before
ranking; an unknown hard property returns `unsupported`. Every satisfied
`prefer` or `avoid` contributes one ranking point; `no_preference` contributes
none. `connection::properties()` supplies the peer endpoint, bound interface,
security mode, negotiated TLS version/cipher, and each requested property's
effective boolean. An absent value identifies an unknown optional property;
`false` explicitly reports a known property that is absent or unavailable.

## Framed messages

The wire format over TCP or TLS is a sequence of frames. A four-byte
big-endian header contains the fragment length in the low 31 bits and a
continuation flag in the high bit, followed by that many payload bytes.
An empty message consists of a single zero-length final frame. There is no
negotiation of message limits; configure peers with compatible limits.

Each connection has one active operation at a time: `begin_next()`/`next()`,
`begin_send()`/`send()`, or `begin_shutdown_send()`/`shutdown_send()`.
An overlapping begin returns `busy`. `message_limits` bounds the message
bytes, frame bytes (up to 64 KiB), queued payload bytes and fragments
(`max_fragments` is 64). The message-size ceiling must fit the configured
frame and fragment product. A smaller queued byte budget independently
limits the payload that a connection may retain for a send or receive.
There is no independent prefetch or queued send. Socket and provider
protocol buffering are separate from this application-payload budget.

`begin_next()` takes a writable `memory::buffer_lease` at least the smaller
of `max_message_bytes` and `max_queued_bytes` long. Do not reuse or access
that range until completion.
The result `message` retains a read-only lease for exactly the delivered
length, which can outlive the connection under the normal memory ownership
contract. It also owns fixed-size `fragment` metadata: `fragment_count`
valid entries with increasing payload offsets and their lengths. Message IDs
are nonzero and never reused within a connection. After a clean TLS
`close_notify` or a plaintext FIN between messages, `next()` delivers an
empty end event (ID zero, no lease or fragments). Later `begin_next()` calls
can observe that end without supplying a lease. An interrupted or malformed
frame produces `framing_error`; an excessive frame length, total length or
fragment count produces `limit_exceeded`. A TLS connection that closes without
`close_notify` between messages reports `tls_failed`.

`begin_send()` retains the supplied `memory::const_buffer_lease` until
terminal `send()` completion. Do not mutate the payload through other
aliases. `send()` returns the number of payload bytes locally accepted by
the socket/TLS provider. It does not acknowledge remote delivery or
processing. `begin_shutdown_send()` starts a plaintext half-close or sends
the authenticated TLS close alert; `shutdown_send()` reports local
completion. Use `next()` to observe peer closure. Destruction closes the
connection without waiting for a peer or sending an alert.

Message operations use their explicit deadline and stop token; the default
has neither. Interruption after a begin reports `expired` or `stopped`,
closes the connection and releases the active leases because the framing may
already have advanced. For a failed send, `error::confirmed_bytes` counts
accepted payload bytes and `error::effects` becomes `unknown` once a write
has been attempted. No failure automatically retries, replays a prefix or
reuses the connection.
