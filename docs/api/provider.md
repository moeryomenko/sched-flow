# Managed CPU task providers (ABI 1)

Use `<sched-flow/runtime.hpp>` and link `sched_flow::runtime` from
`find_package(sched-flow CONFIG REQUIRED COMPONENTS runtime)`. The provider
ABI header, `<sched-flow/provider.h>`, is also usable from C. The installed
runtime supports this ABI on its Linux x86-64 platform. `RT.task_provider` in
the installed feature manifest reports the ABI version, module owner and
direct-link support.

## Module entry point

The provider defines and exports `sched_flow_task_provider_query_v1` with
the C calling convention. The application either resolves
`SCHED_FLOW_TASK_PROVIDER_QUERY_V1_SYMBOL` in an explicitly loaded local
module or passes `&sched_flow_task_provider_query_v1` from directly linked
code. The runtime has no module loader or discovery mechanism.

The query returns an immutable, module-owned manifest or null. Initialize
`sched_flow_task_provider_manifest_v1` with ABI version
`SCHED_FLOW_TASK_PROVIDER_ABI_V1`, its byte size (`sizeof`), and the `run`
function. The returned pointer must address readable native C ABI storage
with at least the two fixed `uint32_t` header fields. Its reported size and
function pointer must be truthful. Registering an unsupported version fails
before the runtime reads later fields. For version 1, the reported size must
cover the callback field; extra bytes are ignored. Registration copies the
recognized data and keeps no pointer to the module's manifest storage.

The module is trusted native code. The query and task callback must not let
exceptions cross the ABI. The task runs on the CPU lane under the normal task
permit. It receives the application context and the FLOW node ID (zero in
V1). It must finish in bounded time, must not block a runtime lane or start
provider-owned deferred work, and must not keep borrowed data after return.
The three `SCHED_FLOW_TASK_PROVIDER_*` outcome constants map to FLOW success,
failure and stopped; an unknown outcome is reported as failure.

No allocation changes owner across this ABI. The application owns and
destroys its control and context; it keeps the context valid for every
potential invocation. Provider code and static storage remain owned and
finalized by the module. If a module finalizer uses application state, the
application keeps that state alive through native unload. The provider
registration, graph reference and close gate do not allocate. The API works
with exceptions disabled and has no loader requirement for a directly
linked provider.

## Setup, submission and retirement

1. Construct a `provider_control` in application storage and call
   `register_task(query)` with the module already held open. Serialize setup
   before concurrent use and do not reenter it from the query. A null query,
   null descriptor or callback, or short supported descriptor reports
   `invalid_manifest`. An unknown version reports `unsupported_abi`. Setup
   failures leave an empty control available for retry. A second registration
   reports `already_registered`, or `closed` after successful close.
2. `acquire(context)` returns a move-only `provider_task`. An empty control
   reports `unregistered`, a closed one `closed`, a concurrent state change
   `contended`, and an exhausted refcount `capacity`. A null context is
   valid if the callback accepts it. Destroy the handle to release its
   reference. Serialize mutation or destruction of an individual handle
   with its use; distinct references can be released concurrently. Keep the
   control alive through all calls and references.
3. Pass the handle to `runtime::try_submit_provider_task`. Provide a
   `flow::description` with one useful CPU node, no edges, access ranges,
   resources, or future requests, and a host completion callback. A malformed
   provider plan or moved-from handle reports `invalid_binding`; a missing
   completion reports `invalid_description`. Retain contention and exhaustion
   report FLOW `contended` and `capacity_exhausted`. Ordinary FLOW admission
   errors, including sealed roots and unsupported routes, are unchanged.
   Rejection does not invoke either callback, and retains no graph reference.
4. An accepted flow independently retains the provider until the host
   completion callback returns and the graph releases its binding. The
   submission handle may be destroyed immediately. Normal FLOW cancellation
   skips or stops work before invocation and still delivers the accepted
   result. Cancellation cannot interrupt a running provider callback.

`provider_control::try_close()` is nonblocking and does not run provider or
loader code. It returns:

| Result | Application action |
|---|---|
| `busy` | Keep the module loaded. The registration remains usable; retry after handles, accepted graphs and callback tails retire. |
| `closed` | The runtime grants unload authorization once. No new references or registrations are allowed on this control. The application may release its native loader reference. |
| `already_closed` | The close authorization has already been granted. |
| `unregistered` | No registration was published. |

Keep the application loader reference from before query through successful
close. Do not call native unload early or concurrently bypass the close gate.
Any loader error is owned by the application and does not reopen the control.
Provider close does not shut down the runtime; runtime join does not close
providers. An open registration must be explicitly closed before destroying
its control. Control destruction never drains work or releases the module.
For multiple registrations from the same module, retire every registration
before releasing the loader reference that backs them.

V1 covers the dedicated managed CPU task path. Raw C++ stage/receiver and
completion function pointers, external vector kernels and I/O services have
their own contracts and are outside this registration ABI.
