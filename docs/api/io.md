# Portable I/O values

Include `<sched-flow/io.hpp>` for `sched_flow::io` and `<sched-flow/net.hpp>`
for `sched_flow::net`. Request the `io` component of the `sched-flow` CMake
package and link `sched_flow::io`. Both headers work independently of native
socket or kernel headers. The installed manifest lists the implemented values
under `partial_modules.IO`; these values require no scheduling profile or
I/O provider.

## Identity, effects and results

- `request_identity` names a logical request with a context generation,
  owner shard index and nonzero logical ID. `native_id` identifies a
  particular native request when relevant and is zero otherwise.
  `resource_identity` additionally distinguishes generations of a resource
  slot. Equality compares every field, including generation and shard.
  `valid()` checks the reserved-zero convention: context generations,
  logical IDs, resource IDs and resource generations are nonzero; shard
  index zero is allowed. Compare identities within the issuing provider's
  identity domain. Identities do not own resources or prove liveness. A
  provider must drain/rekey or reject acceptance before counters could reuse
  a live identity. These fields contain neither pointers nor descriptors.
- `io_error` carries `operation_kind`, `request_identity`, the original
  `std::error_code` (including its category), the confirmed byte count,
  `effect_state`, and `stop_reason` (`none`, `requested`, `deadline` or
  `shutdown`). Construction does not format or allocate diagnostic strings.
  A custom error category must outlive uses of the error code.
- `effect_state::none` asserts evidence of no effect.
  `confirmed_prefix` asserts confirmed transfer progress and the provider's
  documented absence of additional transfer effects. `unknown` is the
  default and permits effects beyond the count; a zero count alone does
  not establish `none`. Non-transfer errors carry zero confirmed bytes and
  still report their effect state.
- `transfer_result` records a successful transfer count and an
  `end_condition`. Only read/receive producers can report `end_of_stream`;
  sends use `none`. A zero-length operation need not indicate end of stream.
- `datagram_result` describes one message with `copied_bytes`, a `peer`,
  `truncated`, and an optional `original_bytes`. A known original count
  includes the copied bytes. An empty datagram is a message.

## Buffers and ranges

`const_buffer` and `mutable_buffer` are byte spans. They borrow payload
storage; copying a span or a list of spans does not extend its lifetime.
`memory::buffer_lease` and `memory::const_buffer_lease` are described in the
[memory reference](memory-account.md). They keep the unit retained and obey
the same account, slot, range and backing rules as any memory lease.

`slice_buffer(buffer, offset, bytes, mode)` checks that the 64-bit byte
arguments fit `size_t`, then slices the lease's authorized span, rather
than the entire reuse unit. The returned lease retains the same real
reuse-unit identity. Failures are `memory_error::invalid_range` for a
missing lease, unrepresentable or out-of-range values and
`memory_error::access_denied` when access would exceed the source mode.
Range checks permit an empty range at the end of a live span.

An `owned_read_result` owns its `buffer` lease. Its `offset` and `bytes`
refer to valid data within that lease, independent of the file position.
`owned_read_result::make` checks this range before returning a result.
Pass an lvalue lease to retain an independent copy; a lease passed by move
is transferred even on failure. `view()` checks the current range and
returns a read-only span or the same typed range error, including if public
fields were changed after construction. Keep a lease covering that range
alive during access to the borrowed span. `end` follows the transfer rules
above. Ownership does not arbitrate conflicting payload access.

## Endpoint values and conversion

`ipv4_address` and `ipv6_address` store 4 and 16 octets in network order;
IPv6 also carries `scope_id` as a host-order `uint32_t`, with zero denoting
no scope. `endpoint` stores the address alternative and a host-order
`uint16_t` port. Construct it from either address and a port; the default
is `0.0.0.0:0`. `port()` returns the port, and `ipv4()` and `ipv6()` borrow
the corresponding address, returning null for the other family. Those
pointers must not outlive the endpoint or a change to its value. Equality
includes address family, all octets, scope for IPv6, and the port. An
IPv4-mapped IPv6 address is still IPv6.
`endpoint_hash` hashes these fields and is suitable for hash containers.
Its numeric result is not a persistent identifier.

`parse_endpoint` accepts `a.b.c.d:port` and `[IPv6%scope]:port`, with an
optional decimal scope for IPv6. IPv4 uses four decimal octets without
leading zeros. IPv6 accepts upper- or lower-case hex fields, one `::` gap
and an optional final dotted-decimal tail. Scope and port are unsigned
decimal with ranges 0–4294967295 and 0–65535 respectively. There is no
whitespace, hostname, scope-name lookup, or URI percent decoding.
Malformed or out-of-range input returns `endpoint_error::invalid_text`.

`format_endpoint` writes into caller storage and returns a view into the
written bytes, with no trailing NUL. IPv6 uses lowercase hex, compresses
the longest zero run of length at least two (leftmost on ties), emits a
dotted tail for IPv4-mapped addresses, and omits scope zero. The result
round-trips through `parse_endpoint`. A buffer of `max_endpoint_text_size`
bytes fits every endpoint; shorter buffers work if they fit the actual
text. `endpoint_error::short_output` leaves the output untouched. The view
remains usable while the caller's storage is alive and unmodified.

The private Linux address bridge copies native fields with checked family
and exact address length, translates the port byte order, and preserves
octets and the IPv6 scope. It rejects nonzero IPv6 flow information, which
has no corresponding portable field. The bridge performs no network I/O.

Value operations and checked conversions do not allocate, block or throw.
Separate values can be used concurrently. Synchronize modifications to a
shared value or text output and follow MEMORY's synchronization and backing
lifetime rules for lease and payload access.

See the [socket service reference](net.md) for owner-side Linux operations.

## Linux ring implementation status

The [Linux ring owner](../../src/io/uring/README.md) implements
bounded admission and native retirement for single-shot operations, including
independent cancellation results and descriptor close barriers. A cancellation
result by itself does not release a borrowed buffer. The implementation is
an opt-in installation; `sched_flow::io` provides the portable vocabulary
independently. The optional `sched_flow::linux_uring` target provides
[FILE senders](files.md) and a caller-driven file context. Its installed
manifest reports the build-time liburing dependency and provider options.
Startup checks live capabilities and any explicit caller kernel pin.
