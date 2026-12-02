# Hardware zero-copy receive readiness

The optional installed `sched_flow::linux_uring` target exposes
`hardware_receive_config`, `hardware_receive_status`, and
`hardware_receive_support(config)` in `<sched-flow/linux_uring.hpp>`, under
`sched_flow::io::linux_uring`.

The query is synchronous, reentrant, nonblocking and nonthrowing. It does not
allocate, retain the input, inspect the host, change network settings, or open
a device. Keep the configuration and its borrowed string views valid and
unchanged during the call. `enable` defaults to `false`. To request preflight,
supply a nonzero interface index, an explicit queue index (zero is valid), and
nonempty interface name, NIC, driver and firmware identities. Kernel release
and build may be omitted; if supplied, both are required. The query checks
configuration shape only. It does not compare the supplied pins to the host.

| Result | Meaning |
|---|---|
| `disabled` | The caller left the profile off. |
| `invalid_configuration` | The request omitted a required identity or used an invalid interface/queue index. |
| `interface_unavailable` | The build lacks the required ZCRX declarations or registration symbol. |
| `unqualified` | The build has the required ZCRX interface, but the hardware receive profile is unavailable through the installed API. |

No hardware receive provider is available through the installed API.
The installed manifest reports hardware receive disabled even when the build
interface is present. Applications may
choose ordinary receive before any native work. No committed hardware receive
is replayed through another backend. `receive_some`, `receive_exactly`, and the
ordinary [receive stream](net.md) do not select hardware zero-copy receive.

## What activation and qualification require

The installed `linux_uring_context` starts its ordinary receive service and
does not accept `hardware_receive_config`. Even on a compatible NIC, it cannot
start hardware receive with the current API. The private code prepares and
decodes requests but has no socket-service owner that can start a dedicated
CQE32 ring, submit requests, deliver hardware leases, drive refills, or observe
registration release during shutdown. Ordinary stream chunks have a separate
ownership contract and are independent of this private lease.

An eventual opt-in startup requires explicit NIC and queue authorization,
live validation of the interface, queue and required ring/opcode behavior, and
comparison of any supplied identity pins. The kernel's
[ZC Rx reference](https://docs.kernel.org/networking/iou-zcrx.html) describes
out-of-band header/data split, flow steering and RSS. The selected kernel
must honor a finite `RECV_ZC` byte limit.

The private decoder exercises a finite TCP request on a dedicated CQE32 ring
contract: the request's byte cap bounds the number of positive CQEs and the
fragment records, plus capacity for the final and cancel CQEs. Only the exact
completed slice is exposed. Each slice's lease gates its refill entry, even
when two slices share a hardware chunk. CQE retirement and refill-ring
consumption do not release the registered area. Reuse additionally requires
confirmed device/registration release after all requests and leases drain.
The model tests use synthetic registration replies, completions and refill
storage. Driver/device qualification requires a named authorized fixture and
evidence of actual DMA placement, lease exclusion, refill and device release
before backing reuse. Opcode presence, successful registration and positive
CQEs (including those produced by kernel copy paths) do not establish DMA.
