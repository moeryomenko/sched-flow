# Comparative workload coverage

Each qualified comparison pins the external version, executable and
loaded reference library. Current-host experiments use standalone
benchmark targets. Reference dependencies are optional.

| Area | Local reference | Current evidence |
| --- | --- | --- |
| Task scheduler | oneTBB | Bounded independent closed-loop tasks |
| Memory allocation | jemalloc and TCMalloc | Shared-resource allocation and worker-local free |
| Vector execution | Highway | Equivalent affine payload and temporal stores |
| Storage | liburing | Bounded raw I/O characterization. The managed FILE transform adds work, so a comparative verdict is unavailable |
| Sender/receiver semantics | stdexec | UNSUPPORTED for this campaign. No equivalent adapter configured |
| General async execution | Boost.Asio, Folly, Tokio, compio | UNSUPPORTED for this campaign. No equivalent adapter configured |
| Concurrent queues | moodycamel | UNSUPPORTED for this campaign. No equivalent adapter configured |
| Other optional references | Taskflow, fio, mimalloc, xsimd | UNSUPPORTED for this campaign. No equivalent adapter configured |

Peer comparison results apply only to the disclosed workload,
resource bounds, and completion semantics. A different API path or
runtime guarantee needs its own qualification.
