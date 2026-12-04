# sched-flow C++ Library — Consolidated Implementation Specification

**Document revision:** 1.1  
**Approved amendment:** A1 — C++23 completion-payload forwarding (§1.2)  
**Approved amendment:** A2 — typed environment discovery for project inline senders (§4.1)
**Approved amendment:** A3 — qualify the native io_uring provider on the current host kernel and liburing (§23).
**Approved amendment:** A4 — accept VM checks for POLL, NET and DEVICE (§23).
**Approved amendment:** A5 — permit deferred native cancellation dispatch in opt-in FILE batching with separate control and data issuers (§28.6).
**Approved amendment:** A6 — separate runtime capability and device authorization from qualification fixtures (§23).
**Specification date:** 2026-12-01  
**Status:** Normative project specification; implementation and performance conformance are not yet asserted.  
**Required language profile:** C++23, `R10-NC23`  
**Integrated platform profile:** Linux, x86-64, SMT-aware CPU execution, io_uring provider  
**Source scope:** General execution, TS/VES memory-tail-latency execution, and asynchronous I/O specifications supplied with this revision.

## Executive definition

The library provides one sender/receiver protocol, one computational worker fabric, and a resource-bound asynchronous I/O provider. The computational fabric exposes a task scheduler (TS) and a vector-execution scheduler (VES). Both interfaces use the same workers and the same admission system. An I/O scheduler identifies an I/O owner agent. It does not create another general computational pool.

The implementation separates execution placement, resource admission, data ownership, cancellation, and reclamation. These mechanisms cooperate through explicit contracts. A scheduler handle alone does not establish a dependency graph, classify a workload, reserve output storage, or prove that a memory access will avoid a page fault.

The primary optimization objective is reliable progress and lower end-to-end tail latency under finite resources. The implementation uses bounded work segments, prepared storage, SMT-aware placement, explicit memory-traffic admission, bounded I/O depth, and safe ownership transfers. Performance policies cannot weaken the sender/receiver protocol or release memory while an execution agent or the kernel can still access it.

This document supersedes conflicting requirements in the three supplied specifications. It retains their useful facilities in named profiles. It is an implementation contract, not an implementation schedule. External reference links have been replaced with a descriptive source register. Bracketed source identifiers identify evidence or design provenance; normative project decisions are stated here.

## Contents

1. Authority, terminology, and profiles
2. Architecture and resource boundaries
3. Public organization and protocol inventory
4. Completion signatures, environments, and domains
5. Core algorithm contracts
6. Operation lifetime and synchronization
7. Cancellation and callback retirement
8. Structured scopes and spawned work
9. Cleanup and owned resources
10. Bounded public queues
11. Timers, races, and repeated operations
12. Reference resources, bulk, erasure, and optional try-scheduling
13. Common storage and resource accounting
14. Managed runtime and accepted flows
15. CPU task and vector interfaces
16. CPU admission and rate accounting
17. CPU progress, fairness, and distributed allowance
18. SMT and native Linux thread policy
19. Vector kernels and explicit memory pipelines
20. Memory preparation and reclamation
21. Compiler-assisted task and dependency descriptions
22. I/O interface and result model
23. I/O ownership, submission, and event-loop progress
24. Native event retirement and I/O admission
25. File operations and durability
26. Sockets and network operation lanes
27. Receive streams and provided buffers
28. Optional io_uring feature profiles
29. I/O stop, deadlines, resource close, and failures
30. Cross-domain handoff and effect preservation
31. Coordinated shutdown and surviving values
32. Optional transport services
33. Telemetry and adaptive control
34. Build, configuration, portability, and ABI
35. Invariants and acceptance requirements
36. Worked contract examples

Appendices define corrections, input traceability, sources, and terms.

## 1. Authority, terminology, and profiles

### 1.1 Requirement language

**MUST** and **MUST NOT** define conformance requirements. **SHOULD** defines a default that may change only through a documented, tested profile. **MAY** permits an optional facility. A numerical setting described as illustrative is not a universal tuning recommendation.

A **completion** is one terminal invocation of `set_value`, `set_error`, or `set_stopped`. A **commit point** is a specified irreversible state transition. A **lease** protects a resource lifetime. A **permit** limits concurrent activity. A **token** in traffic admission is consumed allowance. These terms are not interchangeable.

**Bounded** means limited by a configured count, byte capacity, or primitive-work bound. It does not imply a wall-clock deadline on a preemptive operating system. **Nonblocking initiation** means that `start` does not wait for queue capacity, device completion, or another execution resource. It does not imply lock freedom, wait freedom, or signal safety.

### 1.2 Source priority and compatibility

The selected execution vocabulary comes from P2300R10, with the corrections in Appendix A. The required implementation claims the project profile **R10-NC23**, not full P2300R10, current ISO C++, or an unspecified version of `std::execution`. [S01]

R10-NC23 preserves the selected non-coroutine contracts. It excludes `as_awaitable`, `with_awaitable_senders`, awaitable recognition and connection fallbacks, coroutine frame support, and a coroutine `task<T>` abstraction. CPU state machines and I/O operations use ordinary C++ objects. Coroutine interoperability is outside this implementation specification.

R10 defines public sender decomposition using structured-binding packs. A C++23 implementation cannot claim equivalent decomposition for every arbitrary aggregate by substituting tuples. R10-NC23 supports library sender expressions, documented tuple-like opt-ins, and an explicit project decomposition trait. Opaque third-party leaf senders remain usable through their normal protocol. Exact arbitrary-aggregate decomposition requires a different, explicitly certified language profile. [S01]

For payload arguments to `set_value` and `set_error`, R10-NC23 uses ordinary C++23 perfect forwarding. A payload lvalue retains its cv-qualification and lvalue category; an object prvalue bound at the CPO boundary is forwarded as an xvalue. The selected receiver member call with those forwarded arguments must be well-formed and nonthrowing. In particular, a receiver taking an immovable payload by value can accept a direct member call with a prvalue by guaranteed elision even when the corresponding CPO call is ill-formed. A receiver accepting that payload by reference can still be used. This boundary does not change `connect` result construction, operation-state immovability, or typed-error identity.

Later draft changes, including different marker names and completion-domain rules, MUST NOT be mixed into this baseline. An external execution-library adapter is separately versioned and tested. It does not create a second internal protocol.

### 1.3 Profile matrix

| Profile | Status in integrated library | Contract |
|---|---|---|
| `R10-NC23` | Required | Non-coroutine core, seven corrections, documented decomposition boundary |
| `HOSTED` | Required | Inline/manual resources, run loop, hosted CPU resource, parking and closure |
| `SCOPE` | Required | Project scope profile derived from P3149R3 |
| `CLEANUP` | Required | Environment overrides, proposal cleanup, stronger project cleanup |
| `TIME` | Required | Monotonic timers, races, timeouts, bounded-stack repetition |
| `MEMORY` | Required | Shared arena/lease ownership, reservations, accounting and reclamation |
| `CPU` | Required in integrated Linux build | One TS/VES fabric and managed admission |
| `IO` and `NET` | Required in integrated Linux build | Resource-bound operations and portable network value types |
| `LINUX-URING-7.3` | Required Linux provider baseline | Selected interface subset, runtime feature checks, exact-build validation (§23) |
| `BULK` | Optional | Policy-bearing P3481R1-derived operations |
| `QUEUE` | Optional public module | P0260R19-derived bounded queue contract |
| `ERASED` | Optional | Explicit type-erased protocol boundaries |
| `TRY-SCHEDULE` | Optional, provider-certified | Complete selected signal-safe initiation contract |
| `TRANSPORT` | Optional | Project transport-services binding and bounded connection selection |
| `STATIC` | Optional restricted build | Listed facilities with caller storage; no hidden heap/thread fallback |
| Compiler assistance | Optional build tool | Semantic manifests, cost hints and explicit flow generation |
| Advanced io_uring features | Optional individually | Separate capability and retirement profiles |

NUMA policy, userspace EEVDF, `sched_ext`, coroutine scheduling, arbitrary native-thread preemption, and hard real-time guarantees are excluded. The library uses the ordinary Linux scheduler. It does not claim exclusive access to a physical core, cache, memory controller, or vector execution unit.

## 2. Architecture and resource boundaries

### 2.1 Resource model

```mermaid
flowchart TD
  A["Execution protocol and composition"] --> B["Managed flow and common storage"]
  B --> C["TS and VES interfaces"]
  B --> D["I/O resource operations"]
  C --> E["Shared CPU workers"]
  D --> F["I/O owner agents"]
  F --> G["Native request and buffer ledgers"]
  E --> H["Admission and progress accounts"]
  G --> H
  B --> I["Independent arena owners"]
```

The two computational interfaces have different admission and placement policies. They do not represent two hardware queues. AVX instructions execute on the core occupied by a worker. SMT siblings share substantial core resources, including execution and cache capacity; two logical CPUs are not two independent vector engines. [S14]

An integrated runtime MUST create one CPU worker fabric. A hosted `fixed_thread_pool` uses the same backend design. Constructing an independent pool is an explicit application choice and is outside the single-runtime resource budget.

Each I/O shard has one owner agent and one ring. Owners perform bounded protocol processing and completion delivery. Heavy parsing, decoding, decompression, simulation, and vector work require explicit CPU transitions. An inline `then` runs where its predecessor completes unless an adaptor changes that placement.

### 2.2 Auxiliary resources

A bounded I/O management service MAY execute documented setup or cleanup calls that can block. It MUST NOT accept arbitrary TS/VES work or serve as an overflow computation pool.

A callback-retirement service handles supported generic stop-callback deregistration when that deregistration can wait. Its reserved capacity MUST be independent of blocking I/O management work. Certified internal cancellation adapters can avoid this service.

A storage-maintenance resource performs expensive arena preparation and reclamation. Its ownership may outlive execution threads. Last-lease release in a protected worker path performs bounded bookkeeping; it does not unexpectedly unmap an arena.

These resources have explicit capacities and shutdown obligations. Their work is not hidden in the ordinary CPU queue.

### 2.3 Safety and optimization boundaries

| Mechanism | It establishes | It does not establish |
|---|---|---|
| Scheduler | Execution-resource association and declared completion placement | A memory budget or complete dependency graph |
| Managed flow | Explicit dependencies, storage frontier and descendant rights | Proof of arbitrary C++ side effects |
| CPU traffic ledger | A software envelope for declared segment charges | Exact physical DRAM traffic |
| I/O depth ledger | Bounded active native requests and bytes | Device service-time guarantees |
| Arena lease | Storage lifetime and access permissions | Cache residency or absence of page faults |
| Scope join | Specified child and callback-tail quiescence | Absence of externally retained result values |
| Kernel completion protocol | The release conditions for that native request family | Completion of later application processing |

## 3. Public organization and protocol inventory

### 3.1 Namespace and header contract

The library and CMake package name is `sched-flow`. The C++ root namespace and exported CMake target prefix are `sched_flow`. C++ identifiers cannot contain a hyphen, so the public namespace uses an underscore. Public include paths use the library spelling, for example `<sched-flow/execution.hpp>`.

| Area | Namespace | Public header |
|---|---|---|
| Execution core | `sched_flow::execution` | `<sched-flow/execution.hpp>` |
| Stop and protocol support | `sched_flow` | `<sched-flow/stop_token.hpp>` |
| Synchronous consumers | `sched_flow::this_thread` | `<sched-flow/sync_wait.hpp>` |
| Scope, cleanup, time, bulk, queue | `sched_flow::ext` | Corresponding `<sched-flow/ext/*.hpp>` |
| Hosted reference resources | `sched_flow::execution` | `<sched-flow/hosted.hpp>` |
| Runtime and configuration | `sched_flow` | `<sched-flow/runtime.hpp>` |
| Arenas, leases and reservations | `sched_flow::memory` | `<sched-flow/memory.hpp>` |
| CPU scheduling and kernels | `sched_flow::cpu` | `<sched-flow/cpu.hpp>` |
| I/O types and files | `sched_flow::io` | `<sched-flow/io.hpp>` |
| Socket operations and endpoint types | `sched_flow::net` | `<sched-flow/net.hpp>` |
| Linux provider configuration | `sched_flow::io::uring` | `<sched-flow/io/uring.hpp>` |
| Optional transport services | `sched_flow::transport` | `<sched-flow/transport.hpp>` |
| Explicit interoperability | `sched_flow::interop` | Adapter-specific headers |

The generic extension headers are `<sched-flow/ext/scope.hpp>`, `<sched-flow/ext/cleanup.hpp>`, `<sched-flow/ext/time.hpp>`, `<sched-flow/ext/bulk.hpp>`, `<sched-flow/ext/queue.hpp>`, and `<sched-flow/ext/erased.hpp>` as enabled.

No declaration is added to namespace `std`. CPU, I/O, and extensions use the same CPO objects and tag types. Public headers MUST be independently includable and MUST NOT require Linux headers for portable core types.

### 3.2 Required protocol surface

The core exposes these R10 names with the selected namespace mapping:

| Category | Names |
|---|---|
| Completion | `set_value`, `set_error`, `set_stopped` and their tag types |
| Initiation | `connect`, `start`, `connect_result_t` |
| Scheduling | `schedule`, `schedule_result_t`, `scheduler` |
| Concepts | `receiver`, `receiver_of`, `sender`, `sender_in`, `sender_to`, `operation_state` |
| Markers | `receiver_t`, `sender_t`, `scheduler_t`, `operation_state_t` |
| Environment | `get_env`, `empty_env`, `env_of_t` |
| Queries | `forwarding_query`, `get_allocator`, `get_stop_token`, `get_scheduler`, `get_delegation_scheduler`, `get_completion_scheduler`, `get_forward_progress_guarantee`, `get_domain` |
| Signatures | `completion_signatures`, `get_completion_signatures`, `completion_signatures_of_t`, `value_types_of_t`, `error_types_of_t`, `sends_stopped`, `transform_completion_signatures`, `transform_completion_signatures_of` |
| Domains | `default_domain`, `transform_sender`, `transform_env`, `apply_sender`, profile-limited `tag_of_t` |
| Adaptation | `sender_adaptor_closure` |
| Stop support | `stoppable_token`, `unstoppable_token`, `stop_token_of_t`, `stop_callback_for_t`, `never_stop_token`, `inplace_stop_source`, `inplace_stop_token`, `inplace_stop_callback` |

Support declarations originally placed outside `std::execution` map outside `sched_flow::execution`. The header reference MUST identify this mapping precisely. A standard-library stop token that lacks the selected callback interface requires an explicit wrapper.

Member-based customization, environment queries, and domain transformation follow R10. A mandatory `tag_invoke` protocol MUST NOT be added. Exposition-only names do not become public facilities merely because they appear in paper wording.

The selected `operation_state` concept does not independently require `start` to return `void`, nor does it require every user operation state to be immovable. Library-produced states are immovable. R10 receiver modeling rules, including the final-class restriction, remain applicable. A supported copyable lvalue receiver is not rejected solely because its template argument is a reference.

### 3.3 Public declaration precision

Every public sender factory MUST document: capture ownership; factory/connect exception behavior; completion signatures as a function of receiver environment; completion placement by channel; stop semantics; side-effect commit points; resource and destructor requirements; and allocation boundaries.

Conceptual API listings in this document omit implementation-specific sender class names. They do not permit unspecified runtime semantics. Public headers provide constrained overloads and explicit result types consistent with these contracts.

## 4. Completion signatures, environments, and domains

### 4.1 Signature discovery

For project inline sender expressions, `completion_signatures_of_t<S, Env>` and `sender_in<S, Env>` use the exact environment type. For discovery against a receiver, `Env` is `decltype(get_env(receiver))`: an object type `E` denotes a prvalue, `E&` an lvalue, and `E&&` an xvalue. Preserve cv-qualification. Discovery and connection must agree for each case. In particular, `read_env` can pass an immovable prvalue to a by-value query by guaranteed elision, but cannot move a borrowed immovable `E&&` into that parameter. A query taking `E&&` can accept the borrowed environment; continuations must not move from it merely to forward queries.

The standalone `get_completion_signatures(sender, env)` CPO uses ordinary C++23 forwarding and treats a forwarded rvalue as an xvalue. In the category-sensitive cases above, the typed forms therefore need not equal the R10 result obtained by calling the CPO with `declval<Env>()`. This amendment applies only to project inline sender discovery and does not change `connect` domain selection or the signatures of opaque external senders.

Signatures depend on sender value category and the connected receiver environment. The implementation MUST use the same transformed sender and effective environment for signature discovery and connection. A type query MUST NOT execute a runtime transformation or start work.

Member signature discovery and nested signature declarations follow selected R10 precedence. Awaitable fallbacks are absent in R10-NC23. Invalid compositions fail through constraints or a focused diagnostic, not through an unrelated template instantiation deep in storage code.

Typed errors remain typed. `std::exception_ptr` is added only where a documented action can throw and the selected algorithm converts that exception into asynchronous completion. Receiver completion functions must satisfy their nonthrowing contract. A receiver exception is a contract violation; it is not a second completion.

### 4.2 Result storage

Stored result alternatives must match all declared channels and value categories. Operations that retain results MUST specify whether they decay values, preserve references, or expose const references. References do not extend the referenced object's lifetime.

An operation MUST reserve any storage needed to finish its committed work before that commitment. If capturing a result can throw, the error path must not depend on constructing that same failing result type. Algorithms that require nonthrowing ownership transfer express that requirement as a constraint or documented precondition.

### 4.3 Environment composition

Sender attributes and receiver environments have different roles. Query forwarding MUST follow the selected query classification. An override checks whether its local environment actually supports a query before falling back. A fallback default must not hide a property supplied by its parent environment.

There is no invented process-global `get_scheduler` fallback. An absent query differs from a supported query with a default result. The selected default stop query returns an unstoppable token where applicable. Forward-progress claims remain conservative.

A query result returned by reference remains valid for every use required by the connected operation. Environment wrappers cannot borrow a temporary that dies at `connect` return.

### 4.4 Domain transformation

The implementation preserves early and late domain selection, environment transformation, sender transformation, and algorithm application from the selected R10 model. A domain-visible expression uses a documented decomposition representation. An opaque leaf sender needs no decomposition to connect normally.

Transformation must reach a valid fixed representation. Repeated transformations of the same semantic state are diagnosed or bounded at compile time. Customizations cannot silently drop cancellation, error channels, required cleanup, or declared execution placement.

The compiler-assistance module supplies explicit domain-visible descriptions. It does not assume that every third-party sender is inspectable.

## 5. Core algorithm contracts

### 5.1 Inventory and behavior

| Facility | Required behavior |
|---|---|
| `just`, `just_error`, `just_stopped` | Capture their specified arguments and complete inline when started; construction alone does not execute |
| `read_env` | Query the environment of the connected receiver |
| `then`, `upon_error`, `upon_stopped` | Invoke only for their selected channel and forward other channels |
| `let_value`, `let_error`, `let_stopped` | Retain selected predecessor arguments and start a returned child sender |
| `into_variant` | Normalize successful alternatives into owned variant/tuple storage |
| `stopped_as_optional` | Convert stopped to an empty optional using the corrected child-based normalized value type |
| `stopped_as_error` | Convert stopped to the configured owned error |
| `starts_on` | Schedule initial execution on the selected resource |
| `continues_on`, `schedule_from` | Transfer completion through the selected scheduling operation |
| `on` | Apply the selected R10 scoped transition and return-placement rules |
| `when_all`, `when_all_with_variant` | Combine all children and drain all started child obligations |
| `split` | Start the source at most once and share a retained result |
| Core `bulk` | Apply the selected R10 indexed-work semantics |
| `sync_wait`, `sync_wait_with_variant` | Synchronously consume through the selected result normalization and local progress resource |

The function passed to `then` is invoked as specified. A returned callable remains an ordinary result value. If that function returns a sender, the sender is an ordinary value. Only a dependent-operation algorithm such as `let_value` starts it.

### 5.2 Dependent operations

The selected predecessor values are retained in stable storage. The dependent callable receives the prescribed lvalue references to that storage. The returned child is connected directly into stable operation storage and started once. Callable, connection, and capture failures use the declared error path. Parent completion waits for safe child retirement.

A child may complete inline from `start`. The parent needs a start-in-progress guard and cannot inspect a destroyed child or parent after an external completion.

### 5.3 Execution transitions

`starts_on(scheduler, sender)` schedules the child's initial start. It does not force every later child action to remain on that resource. `continues_on(sender, scheduler)` transfers the predecessor's completion. `schedule_from(scheduler, sender)` provides the selected result-transfer primitive. Target scheduling failure retains its selected ability to replace a predecessor outcome.

`on(scheduler, sender)` performs scoped work and returns as required to the originating scheduler. `on(sender, scheduler, closure)` applies its closure on the selected resource and returns according to the R10 context rules. If the required originating scheduler is unavailable, the composition fails its selected constraints; it does not choose an unrelated global resource. Completion-scheduler queries are exposed only for channels whose guarantee actually holds.

### 5.4 Fan-in

R10 `when_all` requires at least one child. Its ordinary form accepts at most one successful alternative per child; an error-only child is permitted. Values are ordered by child position, not completion order. If any child errors, the combined result is an error. Error takes precedence over stopped. Selection among competing errors is unspecified unless a project extension explicitly orders them.

All child states are connected before any child starts. Every started child must retire before the parent completes. Cancellation requests siblings to stop; it does not destroy them. The implementation uses an independent start guard when children can complete inline.

### 5.5 Shared results

`split` may allocate and connect its shared predecessor during factory construction. The predecessor starts at most once. Its environment is the shared source environment, not the environment of whichever subscriber happens to ask for signatures first. Stored results and signatures use that same environment.

Subscribers receive the selected const-reference result form. The shared storage remains alive during delivery. A subscriber's stop request may request stop of the shared predecessor under this profile; `split` is not an isolated unsubscribe mechanism.

### 5.6 Normalization and synchronous wait

`stopped_as_optional` requires one non-void normalized successful value type. Multiple successful arguments may normalize to one tuple value. Empty-success or error-only inputs require explicit normalization to a non-void value before this adaptor is applicable. The calculation uses the child sender and forwarded environment, not the outer adaptor.

`sync_wait` accepts the selected single-success form and returns an optional tuple. Stopped produces an empty optional. Errors are converted or rethrown according to the selected error mapping. Error-only generic input is not silently assigned an invented successful result. Variant wait first normalizes its input and applies constraints to that normalized sender.

`sync_wait` provides its local run-loop delegation environment. It MUST NOT be invoked on a participating CPU worker or I/O owner when completion requires that same exhausted resource. Managed runtimes diagnose such prohibited blocking where the caller is identifiable.

### 5.7 Core exclusions

The library does not reinstate `ensure_started`, `start_detached`, or the removed `execute` interface as R10 core facilities. Scoped spawning supplies explicit lifetime ownership. Core `bulk` and the optional policy-bearing extension have distinct overloads and semantics; a policy extension cannot silently change the core operation.

## 6. Operation lifetime and synchronization

### 6.1 Four separate lifetimes

An implementation MUST distinguish the public operation state, runtime control record, native request record, and result-storage owner. They can have different retirement times. A receiver may destroy the public operation state during terminal delivery. A cancellation tombstone or zero-copy notification record may need an independent lifetime.

Library operation states are constructed directly in stable storage. A wrapper MUST support immovable states without a hidden move. Guaranteed copy elision or a correctly implemented manual-lifetime construction facility is required. Storage size and alignment are checked before construction.

Destroying an unstarted state destroys its captures and disconnects registrations that the factory/connect contract permits. It does not submit work or wait for an unstarted native request. Destroying a started state before its allowed completion boundary is a caller contract violation. An owning facility retains the actual live state through that boundary; destroying an independent facade is permitted only while the real operation remains owned.

### 6.2 Terminal delivery protocol

Before invoking an external receiver, the producer MUST:

1. Win terminal arbitration exactly once.
2. Make all required output writes visible.
3. Retire or transfer native, queue, timer, and callback obligations that would otherwise access the operation state.
4. Establish valid payload, borrow and guard lifetimes for the entire permitted receiver use. Capture into separate storage only when the particular adaptor defers or owns delivery, under its declared signature/exception contract.
5. Release locks and stop holding any pointer that will be dereferenced after delivery.
6. Invoke exactly one completion function.
7. Finish any independent callback-tail guard without accessing the operation state.

Moving the receiver or payload may itself be constrained to nonthrowing operations or handled through a declared capture-error path. “No access after completion” includes logging fields, releasing a state-owned lock, and reading a next pointer from a potentially destroyed node.

### 6.3 Publication and references

An initialized record is published with release synchronization; its consumer acquires that publication. Completion counters and reference retirement must establish visibility of preceding writes before the finalizer observes them. Atomic reference counts alone do not prove data publication.

Each reference has a documented owner and release event. No producer retains an operation reference solely because a downstream consumer retains its output. Consumers retain an output lease and a stable status record instead. This prevents a cycle in which producer completion waits for a consumer that waits for producer completion.

Recycled identifiers include a generation when the native interface can carry it. When the interface cannot carry a generation, the runtime delays reuse until old events are impossible. A generation counter cannot repair an ambiguous native event after premature reuse.

### 6.4 Administrative work

Bounded runtime administration includes stop observation, permit settlement, native event processing, buffer return, timer removal, and terminal bookkeeping. It has reserved capacity. Arbitrary user receivers, destructors, and cleanup functions are application work. They do not gain unlimited execution by running on an administrative path.

All external callbacks run outside scheduler locks. A callback can reenter the library. Reentrancy must not corrupt queue iteration, admission ownership, or resource closure. Long synchronous completion chains use an explicit trampoline where the library controls recursion.

### 6.5 Closing and finalizer reachability

Multi-owner CPU/provider operations use `Active`, `Closing`, `Draining`, `Finalizing`, and `Terminal` phases or an equivalent proved state machine. A started operation owns a finalizer anchor. Queue membership, executing work, deferred entries and asynchronous registrations each hold counted references or equivalent lifetime guards. Queue-to-worker transfer has no release/reacquire gap.

Useful publication first acquires a publication guard atomically against the closing seal. Closing rejects new useful guards, waits logically for pre-seal publishers to expose or retire their entries, then takes its drain snapshot. Normal completion also seals useful publication before finalization. Closing cannot miss an accepted entry that is still being published.

Preallocated administrative records may transfer existing protected references after the useful-work seal. Permit settlement, callback retirement, close-service rescheduling and terminal delivery do not require new useful-work admission. Closing must leave their progress paths available.

One serialized transition evaluates the finalizer predicate: sealed, no publishers, cleanup complete, anchor only, and not already claimed. It runs on both cleanup completion and reference retirement. The winning transition transfers the anchor into finalizer ownership exactly once. A single gate or correctly designed combined atomic state prevents separately observed predicates from losing the final transition.

Final delivery occurs after all operation-control and runtime locks are released. No remaining guard or destructor may access public operation storage afterward. Statically contained core chains may use structured lifetime proofs instead of reference counting.

## 7. Cancellation and callback retirement

### 7.1 General stop contract

Stop is a cooperative request. It is not preemption, rollback, or proof that no side effect occurred. A value or error may win a race against stop. The selected sender/provider contract determines the terminal result.

Stop registration may invoke the callback immediately. All callback-visible fields, lifetime owners and notification handles must exist before registration. Callbacks installed by protected runtime leaf providers perform bounded flag publication and notification. They do not call arbitrary user code, recursively cancel a graph under a lock, or free the operation they reference. Generic core stop propagation and user-installed callbacks retain their ordinary selected semantics and have no universal bounded-chain guarantee.

Stop-callback deregistration may wait for an invocation on another thread to finish. A short callback body can still be descheduled. Therefore, a generic stoppable token does not establish a nonblocking destructor or a bounded reactor delay. [S04]

### 7.2 Protected execution profile

The integrated runtime provides two supported cancellation paths:

| Path | Requirement |
|---|---|
| Certified internal adapter | Registration, notification and retirement meet the runtime's documented bounded protocol |
| Generic token adapter | Potentially waiting deregistration transfers to the reserved retirement service |

A protected worker/owner MUST NOT synchronously deregister an arbitrary generic callback. The generic adapter owns stable callback storage independently of the public operation state. It transfers retirement ownership once and receives an acknowledgement through a reserved control path. Terminal completion waits for that acknowledgement unless the selected adapter independently owns every callback and stop-state lifetime dependency. Independent callback storage alone is insufficient: an inplace token can refer to a source that receiver completion destroys.

The runtime reserves retirement storage and service capacity before registering any generic external stop callback, including on paths that may later reject acceptance or publication. Retirement capacity is not borrowed from an ordinary full application queue or from a management worker that may be blocked indefinitely in a native call. Exhaustion before acceptance returns a declared resource error. There is no unbounded fallback list. Rejection after callback registration retains the reserved retirement path. Every retirement acknowledgement participates in execution quiescence. Separate service capacity protects owner progress; it does not bound completion time when another callback thread is indefinitely delayed.

Generic core composition outside the protected runtime retains normal C++ callback synchronization. It makes no stronger latency claim.

### 7.3 Stop arbitration

A per-operation state records external stop, deadline expiry, internal failure and runtime closure as distinct reasons. One completion arbitration chooses the final channel under the operation's contract. The first stored stop reason does not necessarily override a complete native success.

Child stop propagation combines parent, scope and receiver stop where required. `unstoppable` masks the specified external token; it does not prevent internal errors, resource closure, or a scheduler's independently produced stopped completion.

After an operation freezes a successful result at its documented commit boundary, a late stop request cannot mutate published values or trigger a second completion. Before that boundary, partial application effects require an explicit error or partial-result policy.

## 8. Structured scopes and spawned work

### 8.1 Interface and association

The SCOPE profile uses `async_scope` and `async_scope_token` as concepts. Its concrete types are `simple_counting_scope` and `counting_scope`. It supplies token retrieval, `nest`, `close`, `join`, `spawn`, and `spawn_future` with the project resolutions below. This is a P3149R3-derived profile, not an assertion of exact unchanged paper conformance. [S05]

Successful nesting acquires an association before returning the nested sender. Moving that sender transfers its association. A supported copy or non-consuming connection obtains a separate association. A consuming connection transfers the existing association to the operation.

Rejected nesting does not connect or start the child. Its sender completes stopped. Its signatures include that possibility whenever rejection can occur dynamically.

### 8.2 Scope states and closure

A scope distinguishes open, closed, joining and joined state. Starting join does not implicitly close the scope. An open joining scope can accept work until its joined transition wins. Once closed, every new association is rejected. Exactly one join operation may be started for a scope.

An accepted parent may own child operation states under its existing association. This is different from acquiring a new association after close. Runtime descendant capabilities do not bypass the public scope's close rule.

An unused scope may be destroyed under its unused-state rules. A used scope requires the selected joined/quiescent state before destruction. A momentary zero association count alone is insufficient. Destruction does not hide a blocking join.

### 8.3 Join and callback tails

An association retires only after the protected child operation's destruction obligation ends. The implementation also acquires an independent callback-tail guard before external receiver delivery. A receiver can destroy its operation and continue accessing scoped resources; join waits for both obligations.

Join is unstoppable with respect to the joining receiver's external stop. Its delivery operation is connected before join starts. The project requires the receiver scheduling environment for the deferred path even if a particular instance completes inline at zero count.

Every terminal **started join** outcome establishes scope quiescence. Scheduling failure after quiescence may complete with a named delivery error. An independently stopped delivery scheduler is normalized to that error, not exposed as stopped join completion. Construction or connection failure before start does not establish quiescence.

Because zero-count join can complete inline and deferred join can complete on a selected resource, the join sender does not make an unconditional completion-scheduler claim for both paths.

### 8.4 Spawn and future results

`spawn` eagerly starts scoped work and may complete inline. Its accepted source must produce only empty value or stopped completion; payload values and errors must be handled before spawning. Allocation selection follows explicit environment, sender attributes where selected, then documented default allocation.

`spawn_future` starts one producer and yields a move-only result sender with one consuming connection. It owns decayed result storage. Consumer stop does not destroy an active producer. Producer association and result-cache lifetime are separate; an unused retained cache alone does not keep the scope busy after the producer and protected callbacks retire.

`counting_scope` combines its own stop request with the nested receiver's stop token. It must not silently replace one with the other.

## 9. Cleanup and owned resources

### 9.1 Environment adaptors

`write_env` applies explicit local query overrides and forwards other supported queries. `unstoppable` supplies the selected stop override. These adaptors preserve unrelated environment properties and do not invent a default scheduler. [S06]

### 9.2 Two cleanup guarantees

`finally(primary, cleanup)` retains the selected proposal behavior. It captures the primary outcome, then starts cleanup. Successful empty cleanup forwards the primary outcome. Cleanup error or stopped completion replaces it. If capturing the primary outcome fails, this proposal-derived adaptor can skip cleanup.

`finally_always(primary, cleanup)` is a stronger project adaptor. It connects cleanup before starting primary, reserves independent error storage, and starts cleanup exactly once even when primary-result capture fails. Its guarantee begins after successful connection. Cleanup completion still follows its declared result precedence.

Both variants require empty successful cleanup; cleanup senders with nonempty successful payloads are rejected. `finally_always` owns decayed primary outcomes and includes capture failures in its declared signatures. These names MUST NOT be interchangeable. Code that relies on guaranteed cleanup after capture failure uses `finally_always` or `with_resource`.

### 9.3 Owned resource composition

`with_resource(acquire, use, release)` has this contract:

- Acquisition produces one owning handle with nonthrowing transfer.
- `use(handle&)` returns the sender for useful work.
- Calling and connecting `release` are nonthrowing under the accepted handle contract.
- Release produces empty success or a declared error, and has no stopped outcome.
- Release masks external cancellation and starts exactly once after every successfully acquired resource, including use-factory, connection, and capture failure.
- The use operation is destroyed before release invalidates resources borrowed by that operation.
- A release error replaces the use outcome, while a diagnostic record may retain the prior outcome.
- Every release outcome leaves ownership either safely released or explicitly retained in a documented recovery owner. It never silently abandons a live native resource.

Partial acquisition failure performs its own cleanup. No use result may escape a borrow that becomes invalid at release. An owning result lease is permitted when it has an independent lifetime.

Runtime cleanup capacity is reserved before useful effects commit. Expensive user cleanup is scheduled as application work. A resource-close sender qualifies for unstoppable release only under its explicit close contract.

## 10. Bounded public queues

### 10.1 Interface and capacity

The optional QUEUE module follows the selected P0260R19-derived contract. It provides fixed positive capacity, synchronous `push`/`emplace` returning Boolean status, `pop` returning an optional value, nonwaiting insertion status, `try_pop` returning an expected value/status, sender-valued asynchronous push/pop, and closure. [S07]

Status values include `success`, `empty`, `full`, `closed`, `busy`, and `busy_async`. A documented spurious empty/full result is not a global observation of the queue. Blocking synchronous methods are prohibited on execution agents whose progress they can consume.

The queue allocates its internal element storage during construction. Asynchronous waiter nodes belong to stable operation states. Payload allocation by the user's type is a separate concern.

### 10.2 Captures and commit points

A lazy asynchronous push owns its captured value or an explicitly documented borrow. Its factory's exception specification reflects actual copy/move construction. It cannot be declared nonthrowing merely because submission is deferred.

Each operation has one linearization point for insertion, removal, or direct producer-to-consumer transfer. Stop that wins before commitment removes the waiter. Stop that loses to commitment does not undo the action.

A throwing move from a committed pop consumes the element under the selected contract. It is not silently restored. Closing rejects new insertion while allowing already stored values to drain. Empty closed asynchronous pop completes with the declared closed error, not stopped.

### 10.3 Delivery and memory ordering

The asynchronous operation obtains its receiver scheduler and connects delivery before publishing a waiter or committing an action. Delivery failure reports whether the queue action committed. Independent scheduling stop after commit becomes a delivery error. An undeliverable popped value is destroyed safely; it is not returned to the queue.

No callback executes under the queue lock. The public queue preserves the selected cross-queue sequential-consistency ordering contract. Per-element release/acquire alone is not a sufficient proof. This stronger public contract does not automatically apply to private CPU deques or I/O mailboxes.

Queue destruction requires closure and the absence of all operations, waiters and unstarted senders that still reference it.

### 10.4 Managed-runtime accounting

Element capacity does not bound waiting producers or captured payloads. Managed use additionally charges waiter records, retained captures, result storage and delivery records. Arbitrary unstarted sender graphs constructed by callers remain outside the runtime-owned allocation bound until they are explicitly adopted.

When a managed frontier lacks storage for another waiter, the operation returns a resource error. It does not grow an overflow heap queue or block a worker until storage appears.

## 11. Timers, races, and repeated operations

### 11.1 Timer contract

The TIME module provides `schedule_at(scheduler, deadline)` and `schedule_after(scheduler, duration)` for schedulers with the declared timed-provider capability. The generic scheduler concept alone is insufficient, and there is no hidden global timer fallback. Absolute deadlines use the library monotonic clock domain. Relative duration begins at operation start. Past and nonpositive deadlines become eligible promptly. Unrepresentable durations/deadlines return `invalid_deadline` through the declared path.

Timer success is delivered on the supplied scheduler. Eligibility is not an exact execution-time guarantee. The timer operation owns stable heap/wheel linkage and removes it before terminal delivery. Manual contexts advance only through explicit test-clock operations.

Linux uses an explicit conversion to `CLOCK_MONOTONIC`; the representation and epoch of `std::chrono::steady_clock` are not assumed to be interchangeable with native timestamps.

### 11.2 First-terminal race

`when_any` requires at least one child and chooses the first terminal outcome under one atomic arbitration. It returns the selected child index with owned normalized value/error storage; a stopped winner produces stopped. Capture failure becomes the winner's capture error.

All children are connected before any starts. If cancellation wins before the start phase begins, no child starts. Once that phase begins, every connected child starts exactly once, including children started after an inline winner. Those children observe the internal stop request. All started children drain before parent completion. A losing error does not replace the winner.

This is a first-terminal operation, not a first-success connection selector.

### 11.3 Timeout contract

`timeout_after` arms its timer before authorizing primary start. One serialized winner transition selects among the primary outcome, timer expiry, timer-provider error, independent timer stop and downstream stop. Primary completion preserves its captured outcome; expiry maps to timeout error; provider error is preserved; independent timer stop maps to `timer_unavailable`; downstream stop maps to stopped. Result-capture failure uses the declared capture-error path.

Primary start has its own authorization transition. If another winner is already fixed before authorization, the primary remains unstarted. Otherwise it starts exactly once even if stop arrives immediately afterward. A selected winner requests appropriate loser cancellation. The result is delivered only after every started primary/timer obligation drains. No loser error replaces an already selected winner.

Timeout does not prove that a write, send or other effect did not happen. It does not provide a bound on native cancellation, receiver execution, or storage release. Native I/O deadlines provide richer progress/effect reporting for effectful operations.

### 11.4 Repetition

Repeated operations construct a fresh child operation state for each iteration. A trampoline limits synchronous stack growth. Repetition preserves resource identity, stop propagation and owned state. Persistent native receive uses a separate stream control; it is not implemented by recursively restarting one public operation state.

## 12. Reference resources, bulk, erasure, and optional try-scheduling

### 12.1 Hosted resources

The library supplies an inline scheduler, manual execution context, R10 run loop, and hosted fixed-thread resource. Scheduler handles are inexpensive, nonthrowing copy/equality/swap/destruction values. A handle destructor does not join threads.

`run_loop::finish()` persists even if called before `run()`. The run loop drains accepted queued work and returns when finishing and empty. It does not reset a prior finish request. This is separate from integrated-runtime root closure.

Manual contexts expose `run_one`, `run_until_idle`, an explicit work-limited run facility, and explicit time advancement. `run_one` executes at most one ready operation. `run_until_idle` can continue indefinitely under continuous production; only the work-limited form bounds its operation count. They never advance clocks merely to make a pending operation complete.

The provider advertises only the forward-progress guarantee it can establish under its constraints. The integrated CPU and I/O schedulers use conservative weakly-parallel claims where resource admission or external scheduling prevents a stronger promise.

### 12.2 Policy-bearing bulk

The optional BULK module provides `ext::bulk`, `bulk_chunked`, and `bulk_unchunked` with an explicit execution policy and nonnegative integral shape. [S08] Core R10 bulk keeps its selected default-loop behavior for a negative signed shape, including no indexed invocations; the extension does not retroactively impose its nonnegative precondition on core bulk.

The callable meets the selected copy-constructible requirement. `seq`, `unseq`, `par`, and `par_unseq` express permitted invocation relationships, not a guaranteed number of parallel workers. Successful execution covers the specified range exactly once. Checked arithmetic prevents range overflow.

Chunking uses bounded chunk records, not one allocation per element. A selected zero-range chunked fallback may invoke the callable with an empty range. Retained predecessor values have the selected lvalue form unless a documented customization permits copies.

Callable exceptions produce the declared asynchronous error; they do not inherit an unrelated parallel-STL termination rule. Stop/error drains all started chunks before parent completion. A VES customization requires a registered kernel and valid access/charge metadata; an arbitrary `par_unseq` lambda is not automatically a VES kernel.

### 12.3 Explicit erasure

The ERASED module provides `any_sender<Signatures, EnvContract>`, an erased receiver, and an erased scheduler. Each boundary declares supported queries, storage alignment, inline-storage capacity, allocator policy and allocation behavior. Unknown environment queries are not silently preserved.

Connected erased states remain stable. Small-object optimization cannot move an active state. Static sender chains do not pay an implicit allocation or virtual-dispatch cost merely because the erased module is enabled.

### 12.4 Optional signal-safe scheduling

The TRY-SCHEDULE profile uses the selected `try_scheduler_t`, `try_scheduler`, `try_schedule`, and `would_block_t` vocabulary. [S09]

The operation makes one attempt when started. Capacity failure completes terminally with `would_block_t`; retry requires a new connected operation. `start` does not return a hidden Boolean acceptance result.

Advertising this profile requires the complete selected signal-safety contract, including immediate completion, callback/token handling and all invoked receiver code. Construction and connection occur outside the signal handler. A try-lock, lock-free queue, or ordinary nonblocking admission path does not by itself qualify. Unsupported providers MUST omit this capability instead of weakening its meaning.

## 13. Common storage and resource accounting

### 13.1 Root memory invariant

CPU, I/O, queues, result caches and managed flow frontiers use one root storage account:

\[
U + R \leq B_{\mathrm{retention}}.
\]

`U` is the capacity of unique retained allocation/reuse units. `R` is storage capacity promised to accepted work but not yet materialized. `B_retention` is the configured root bound. Materializing a promise transfers its charge from `R` to `U`; it does not acquire a second allowance. A promise covers actual reusable-unit capacity, including alignment and allocator rounding, rather than only payload length.

A separate allocated/mapped-capacity bound includes idle arena pools. Retained capacity, reserved capacity, prepared capacity, registered capacity, mapped bytes, resident pages and process RSS are separate metrics. The runtime MUST NOT present their values as interchangeable. The baseline rejects a retention-cap update below current `U + R`. An optional drain-only transition can stop new acceptance, but cannot revoke a promise required by accepted work or claim that the smaller bound already holds.

### 13.2 Allocation identity and leases

A reusable unit has a stable owner identity, generation, capacity, alignment, preparation status and reclamation owner. A lease identifies that unit plus an authorized byte range and access mode. Slices retain the parent unit; their lengths do not replace the unit's retained-capacity charge.

Copies and moves of leases do not reacquire root unique bytes. The first active retention adds the unit's capacity to `U`; the final application/kernel access and reuse obligation release it. Returning a reusable block to an idle pool can release `U` while leaving allocated capacity unchanged.

Registration alone is a separate obligation. An idle registered arena need not be charged as an active payload twice. A buffer offered for kernel receive is actively retained even before a consumer exists.

Integrated CPU/I/O lease transfers retain the same root-account identity. A foreign runtime import requires an explicit adoption policy or a conservative foreign-retention charge; it cannot silently erase the source account or claim global deduplication across unrelated roots. Borrowed pointers without common owner identity are charged conservatively. Address overlap is not sufficient proof of identical ownership or generation. Per-scope attribution can deliberately count a shared unit in multiple scopes; those attribution totals MUST NOT be summed as root unique storage.

### 13.3 Required accounts

| Account | Acquired at | Released at |
|---|---|---|
| Unique retained storage | First protected retention of a unit | Final access/reuse obligation ends |
| Future output/scratch capacity | Acceptance of a bounded frontier | Materialization or abandonment |
| Operation/frontier metadata | Acceptance or authorized bounded expansion | Safe record destruction |
| CPU traffic tokens | Segment commit | Time refill only |
| CPU active permits | Segment commit | Segment exit and settlement |
| I/O device operations/bytes | Native request admission | That execution obligation finishes |
| Native request identities | Before native publication | All target/control events retire |
| Result/delivery records | Before result-producing commitment | Safe delivery, destruction or transfer |
| Pipeline-demand lease | Before upstream production is admitted | Declared downstream release point |
| Stream/connection capacity | Creation or acceptance | Safe adoption/closure as defined |
| Arena mapping capacity | Allocation/preparation | Mapping reclamation |

A native CQE does not refund CPU traffic tokens. A device permit can return while a consumer still retains the result buffer. A zero-copy memory lease can remain after transfer ordering has advanced.

### 13.4 Reservation transaction

Root acceptance atomically acquires the required lifetime resources or acquires none. The baseline uses a short nonblocking admission transaction and reports capacity exhaustion when the complete lifetime reservation cannot fit. A retryable contention-deferral path requires its own already owned bounded record and retained-input charge. It cannot create an unaccounted queue of pending starters. No path waits while holding a subset of the required resources.

The reservation includes an executable progress frontier: metadata, next-stage storage promises, terminal delivery, cancellation and cleanup records needed to reach the next safe release point. Arbitrary future graph growth is not prepaid. Expansion beyond the frontier obtains a new authorized reservation or completes with a declared resource error.

Control records have independent fixed capacity. Application exhaustion cannot prevent release of an already accepted reservation.

### 13.5 Reclamation placement

Last-lease release performs bounded reference/account updates and enqueues or records reclamation through an already owned path. Protected workers and I/O owners MUST NOT perform unbounded destructors, filesystem calls, `munmap`, or arena-wide maintenance as an incidental last-reference action.

The storage-maintenance owner remains available until its final reclamation obligations end. An application may instead retain arena ownership and reclaim explicitly on an external thread. The chosen policy is part of configuration and result-lifetime documentation.

## 14. Managed runtime and accepted flows

### 14.1 Public runtime surface

The integrated interface contains these operations; exact sender implementation types are intentionally opaque:

```cpp
namespace sched_flow {
  enum class shutdown_mode { drain, cancel };
  class runtime;
  class runtime_owner;                  // movable unique ownership
  struct runtime_config;
  struct initialization_error;

  std::expected<runtime_owner, initialization_error>
  make_runtime(runtime_config const&);

  // runtime members:
  // cpu::task_scheduler task_scheduler() const noexcept;
  // cpu::vector_scheduler vector_scheduler() const noexcept;
  // io::scheduler io_scheduler(io::shard_id) const noexcept;
  // void request_shutdown(shutdown_mode) noexcept;
  // sender when_quiescent();
  // void join();                       // external coordination only
}
```

Creation validates configuration, initializes required pools/resources, and reports a structured initialization error. Publication of a usable runtime occurs only after all mandatory capabilities are ready. Failed initialization unwinds owned resources safely.

`runtime_owner` destruction requires joined execution resources or an explicitly unused state. It does not hide a potentially unbounded blocking join. A diagnostic build reports a violated destruction precondition; the production contract-violation policy is explicit.

Scheduler/resource handles retain stable control identity and generation. They can safely report closure after execution stops. They do not keep worker threads running merely because a value handle exists.

### 14.2 Root acceptance and descendants

The runtime has an external-root gate. Successful acceptance establishes one flow identity, bounded storage frontier, cancellation owner, class authorization and descendant capability. The capability is internal and unforgeable through public priority fields.

Sealing roots rejects unrelated new submissions. Already accepted descendants can still use their reserved CPU and I/O paths while the flow drains. Descendant submission cannot exceed the frontier, create an unbounded recurrence, or revive a closed public scope association.

Ordinary generic senders can run without a managed-flow description. Their protocol remains valid, but the runtime cannot claim a complete graph, exact memory frontier, or compiler-proven dependency ordering for them.

### 14.3 Flow description

A managed flow contains stable node IDs, declared inputs/outputs, dependency edges, access ranges or symbolic resource IDs, execution class, target resource, bounded expansion rules and failure policy. A graph instance binds symbolic resources to actual ownership generations and ranges.

Read/read access can run concurrently. Overlapping write/read or write/write access requires an ordering edge or an explicit synchronization primitive. An ordering edge is a semantic prerequisite; a locality preference is only a scheduling hint.

Successors become ready only after required producer status and data publication. Failed or stopped producers follow a declared skip, error-propagation or cleanup edge. A scheduler must not dispatch a dependent kernel merely because its input pointer is non-null.

### 14.4 No cross-resource active-permit hold

A stage MUST NOT hold a CPU active permit while waiting for I/O, hold a completed I/O device permit while waiting for CPU processing, or hold a scheduler lock across another resource's response.

Persistent storage reservations and leases may cross those waits. A pipeline-demand lease limits outstanding upstream production until the consumer reaches its declared release point. It is not a CPU execution permit.

A stage requiring multiple active resources acquires its complete legal set at execution eligibility or releases partial acquisitions immediately. The baseline does not use a distributed blocking transaction between ring owners and CPU workers.

## 15. CPU task and vector interfaces

### 15.1 Scheduler roles

`cpu::task_scheduler` accepts logical, support and general computational tasks. `cpu::vector_scheduler` identifies the same fabric with vector placement policy. Both model the selected scheduler concept. Their scheduling senders deliver successful empty completion on a fabric worker and report the matching value completion scheduler. Equality uses stable context identity/generation and view identity. Early error/stopped paths need not have that placement. CPU operation senders advertise value affinity only when their reserved final-delivery path guarantees it; a final retirement callback running elsewhere must route that value before delivery.

Registered vector execution uses `cpu::dispatch`, not the mere presence of a VES scheduler in an expression. `schedule(ves) | then(f)` schedules arbitrary `f`; it does not prove that `f` uses AVX, has a registered kernel identity, or obeys a memory bound.

The required CPU surface includes:

| Facility | Purpose |
|---|---|
| `submit(task_scheduler, task_descriptor, callable)` | One classified finite task or explicit task step |
| `dispatch(vector_scheduler, kernel_handle, bindings, dispatch_options)` | Registered, validated vector work |
| `execute_flow(context, compiled_flow, bindings, flow_options)` | Managed graph instance |
| `register_kernel(context, kernel_manifest)` | Setup-time kernel variant validation |
| `prepare_arena(context, arena_descriptor)` | Asynchronous/setup preparation through maintenance ownership |
| Scheduler query methods | Stable identity, environment attributes and conservative progress |

`submit`, `dispatch`, `execute_flow`, and the asynchronous `prepare_arena` interface are lazy sender factories. They capture or explicitly borrow their arguments under documented lifetime rules. Kernel registration is a setup-time synchronous operation returning an expected kernel handle/error; scheduler queries are ordinary nonthrowing queries. `connect` creates stable operation state. `start` makes bounded acceptance/publication attempts and does not wait for capacity.

### 15.2 Task description

A task descriptor contains a stable code/task ID, authorized service class, monotonic deadline if any, dependency identity, memory access classification, finite segment contract, declared/estimated traffic charge, scratch/output requirement, placement hints and numerical-policy identity where relevant.

Classification distinguishes a proven declared bound, a profiled estimate and uncharacterized work. A profile estimate is never relabeled a proof. Protected classes can reject uncharacterized work or admit it under a separately documented conservative policy. Their telemetry records that choice.

The standard scheduling sender has no complete knowledge of the user's receiver chain. Any implicit receiver work falls outside claims that depend on an explicit segment description. The managed profile requires substantial computation to appear at a classified node boundary.

### 15.3 Kernel manifest

A kernel manifest identifies code and ABI version; required ISA/OS state; permitted CPU set; alignment; access extents; alias rules; vector width; tail method; scratch and output bounds; traffic model; prefetch/store modes; finite tile options; numerical behavior; and failure/exception policy.

The VES path selects an AVX2-or-better registered variant. FMA and AVX-512 requirements are separate capability bits. A variant may contain scalar tail instructions. It must not silently replace the entire vector job with an unregistered scalar implementation.

Unsupported kernels fail before execution, or an explicitly selected TS alternative runs as a different operation. Runtime dispatch does not discover illegal instructions by attempting them.

### 15.4 Numerical contracts

A kernel declares whether it permits reassociation, fused operations, approximate reciprocal operations, denormal-mode changes and variable reduction order. Deterministic mode fixes variant selection and reduction structure within its stated platform/compiler scope.

The runtime does not promise cross-ISA bitwise equality by choosing the same task graph. Compiler flags and floating-point environment are part of the kernel manifest. Temporary state changes are restored before the worker executes unrelated work.

## 16. CPU admission and rate accounting

### 16.1 Immutable segment plan

Before admission, the scheduler fixes the segment's kernel variant, tile dimensions, packing, prefetch distance, prefetch mode, store policy, scratch, output and traffic charge. Packing, conversion, tail processing and publication costs are included. A worker cannot consume a cheap admission and then select a more expensive variant.

The baseline charge is a nonnegative vector:

\[
q = (R_d, W_r, A_i, P_f),
\]

where `R_d` is modeled read-line work, `W_r` is modeled write work, `A_i` is an additional irregular-access admission dimension, and `P_f` is a prefetch-request dimension. Units and line size belong to the profile. `A_i` is not counted again as additional physical bytes. A charge is a software model, not a PMU reading or a guarantee about DRAM transactions.

### 16.2 All-or-none commit

Admission checks dependency readiness, stop/closure state, deadline, lifetime reservations, class/root balances, execution permits, physical-core policy and ISA eligibility. It acquires the complete set or none.

The baseline uses one short gate for authoritative balance and permit state. A failed gate attempt defers without spinning indefinitely. No user callable executes under the gate. The terminal/stop authorization and the commit transition share a defined serialization order.

The worker first claims dependency-ready queued work and validates its actual worker/core placement. Commit occurs immediately before execution, followed only by bounded nonthrowing bookkeeping. A queued or deferred item holds no active CPU permits. There is no ordinary queue hop after execution commitment. The segment owns consumed tokens and active permits; postcommit abandonment still uses the exit path and does not refund its charge.

### 16.3 Token invariant

For each charge dimension, the root bucket satisfies, over a fixed configuration interval:

\[
C(t_1,t_2) \leq B + r(t_2-t_1),
\]

where `C` is committed software charge, `B` is burst capacity and `r` is refill rate. The implementation uses monotonic elapsed time and checked fixed-point or sufficiently wide integer arithmetic.

Refill saturates at capacity. Excess fractional credit at a full bucket is discarded under the selected fixed-point rule; it cannot reappear as a future hidden burst. Zero-rate buckets admit only available finite allowance.

Consumed traffic tokens are never refunded after commit, including cancellation before the kernel body begins. Cache hits, yields, epoch transitions, task retries and permit release do not regenerate them. CPU active permits are separately returned at segment exit.

A physical issue may occur after its segment's admission. The implementation can bound declared outstanding inventory by active segment count and maximum segment charge. It cannot infer an identical sliding-window bound on physical DRAM issue without additional hardware evidence.

### 16.4 Hierarchical classes

Public service classes are `critical`, `interactive`, `normal`, `bulk`, and `background`. A context/scope authorizes the classes its callers may request. Control and dependency rescue are private capabilities.

A class transaction debits both class and root allowance exactly once. Root balances bound aggregate traffic even if every class is active. For each dimension, the sum of class rates does not exceed the root rate, and the sum of class bursts does not exceed the root burst. At the same accounting timestamp, the sum of class available balances does not exceed root available balance. Rescue is included in these sums. Refill and root/class reconfiguration preserve these conditions as paired transactions. Optional lending transfers identified uncommitted entitlement; it does not create allowance. Priority does not create tokens or memory capacity.

A bounded rescue allocation may advance a critical predecessor whose consumer is waiting. Its authorization comes from the dependent flow, its lifetime is bounded, and its charge still reaches the root ledger. Rescue cannot turn arbitrary background work into control work.

### 16.5 Configuration and observation modes

The controller supports `Observe`, `Fixed`, and `Adaptive` modes. Observe mode records shadow charges without using traffic-token deficits to deny useful work. Hard storage, queue, native-lifetime and concurrency bounds remain enforced in all modes.

The baseline Observe-to-enforced transition drains relevant work, installs zero root/class balances and resumes timed admission. An optional grandfathered transition also starts with zero spendable balances and accounts for every existing active segment against the corresponding permits and declared outstanding inventory. A silent switch with full new buckets plus unaccounted old work is invalid.

On rate change, refill to the change instant using the old rate, then install the new rate. A burst increase does not manufacture immediately spendable allowance. A burst decrease clamps available balance and reconciles outstanding grants under Section 17. The simple baseline drains distributed grants before reconfiguration.

### 16.6 Segment exit

At exit, the segment publishes status and any required stores, then settles permits and references. If the admission gate is temporarily unavailable, a preallocated exit record owns those obligations until settlement. The operation cannot complete or reuse its storage while that record still accesses it.

Terminal success is frozen once after all necessary segment and publication conditions. Final stop/deadline arbitration occurs before that freeze. A later stop cannot undo publication. A successful freeze is followed only by nonthrowing publication and one completion.

## 17. CPU progress, fairness, and distributed allowance

### 17.1 Deferral reasons

Every deferred operation records a reason with a progress source: dependency completion, capacity release, token refill, timer expiry, core permit release, grant return, or shutdown. Gate contention has its own progress source: a gate-release generation notification or bounded timed retry. Otherwise a final contender could park while every substantive resource predicate is already satisfied. An operation is not repeatedly polled without a reason to expect progress.

For a positive token deficit, earliest refill eligibility is based on the maximum required deficit/rate across charge dimensions. A dimension with no deficit contributes zero even if its refill rate is zero. A positive deficit with zero rate requires another legal variant, a configuration transition, or an explicit admission error.

At least one live timer source remains responsible for refill/deadline wakes when all CPU workers are parked. This may be an elected timed worker or an existing owner timer service. A versioned predicate and recheck protocol prevents a publish/wake/park race from losing the last wakeup.

Ready scans are bounded and use a rotating cursor or equivalent fair index. One permanently blocked head item does not monopolize every scan.

### 17.2 Fitting requests and starvation

Every admitted segment must fit the configured minimum legal capacities. Oversized work is split before admission, routed to an explicit alternative profile, or rejected. A request cannot become legal merely by waiting longer.

A large legal segment can starve if younger small segments continually consume refill. After a configured age or bypass bound, the scheduler grants it an accumulation turn. Conflicting younger consumption pauses, available allowance accumulates, and idle grants are recalled. Unrelated work and administrative progress continue.

Execution permits require a corresponding fair service opportunity. Token accumulation without a chance to obtain permits is not a complete progress argument. Guarantees are conditional on required dependencies and active finite work eventually releasing their obligations.

### 17.3 Optional distributed allowances

The central gate is the correctness baseline. An optional optimization distributes uniquely identified allowance grants to workers or cores. For each bucket:

\[
A + E \leq B,
\]

where `A` is centrally available balance and `E` is issued allowance not yet acknowledged as spent or returned, including locally spent but unreported charge. Grant issuance transfers `A` to `E`. Local consumption reduces the grant's usable balance. For newly acknowledged spending `s`, settlement performs `E -= s` and leaves `A` unchanged. For acknowledged unused return `u`, it performs `E -= u` and returns `u` to `A` subject to the capacity rule. Reports and returns are idempotent and generation/sequence checked.

The root treats unreported spending conservatively as still outstanding. It refills only into headroom `B - A - E`. On processing a report, refill is calculated before releasing the conservative outstanding amount; the freed headroom cannot retroactively earn credit for the prior interval.

Grant expiry is not proof of holder quiescence. Recall requires an acknowledgement that no holder can still consume the recalled amount. The profile configures a positive central reserve and a maximum total outstanding-grant bound. Recall has a progress path independent of ordinary payload work. Progress remains conditional on holder acknowledgement or proved quiescence; an unresponsive holder cannot be assumed reclaimed by expiry. A grant authorizes only token spending. It does not confer an active permit, retention capacity, ISA eligibility, class authorization or permission to bypass closure.

Before a smaller cap becomes active, the baseline recalls and reconciles distributed grants. If the requested `B_new` is below outstanding allowance, it remains a pending target: available balance is zero and the bucket is drain-only for new central allowance. The previous active accounting bound remains applicable until reconciliation establishes the new invariant. For an unused return `u` during this transition, first compute `E' = E - u`, then:

\[
A' = \min(A + u,\; \max(0, B_{new} - E')).
\]

Arithmetic is checked before unsigned subtraction. Root/class grant transactions are paired. The baseline fully recalls grants before activating a changed capacity. A more concurrent profile may activate a pending cap only after proving `A + E <= B_new` for every paired account, with carried obligations and rate/refill transition time explicitly recorded. It must not claim the smaller charge envelope during the preceding reconciliation interval.

### 17.4 Safe adaptive policies

A policy cannot simultaneously reduce the minimum legal burst below every useful tile and expect progress. Disabling prefetch selects a demand-only kernel plan with a corresponding charge. It does not leave a task permanently waiting for a zero-rate prefetch bucket.

Administrative paths never consume ordinary application traffic tokens, but their work is bounded and measured. This exemption does not include arbitrary completion chains or user destructors.

## 18. SMT and native Linux thread policy

### 18.1 Topology and worker count

The CPU backend discovers the effective allowed CPU set, online state, physical-core identity, SMT sibling sets, and cache-sharing groups. Its usable topology is the intersection of discovered topology and the process/thread's effective restrictions. CPU numbers are not assumed to be contiguous or arranged as adjacent sibling pairs.

Worker count is derived from usable physical cores and the selected SMT policy. A default throughput experiment may use one worker per allowed logical CPU, but the latency policy controls how many siblings execute pressure-sensitive work concurrently. Worker count and active-work permits are different settings.

No NUMA placement, NUMA allocation API, or NUMA migration policy is part of this design. Cache/core topology is still used for locality and contention decisions.

### 18.2 Sibling policy

The conservative VES policy admits at most one pressure-sensitive vector segment per physical core until measurements justify a different pairing. Its sibling may run a bounded compatible TS segment, remain parked, or run another vector segment under a validated throughput profile.

Task compatibility is a measured classification, not a rule that all scalar work is cheap. A scalar pointer chase can contend for load machinery and cache misses; a vector arithmetic tile can be primarily compute-bound. The policy records pair types and their effect on latency and throughput.

Affinity reduces migrations but does not reserve a core. Other processes, interrupts and kernel activity remain possible. The runtime cannot guarantee that an inactive sibling stays unused by the operating system.

### 18.3 ISA and migration domain

Each worker's legal execution domain must support its selected instruction set and required OS-managed state. AVX admission checks CPU capability and OS state support; FMA and wider-vector variants have additional requirements. Dispatch code itself is compiled for the portable baseline.

If a worker can migrate across different capabilities, dispatch uses their supported intersection or a certified placement arrangement. A check after migration cannot repair an already executed unsupported instruction. Affinity/cpuset/hotplug changes trigger controlled quiescence and revalidation where the deployment can guarantee it; otherwise the supported deployment contract requires a stable certified execution domain.

Core implementations, ISA-specific kernels and feature detection use separate build boundaries. Link-time optimization must not introduce unsupported instructions into baseline paths.

### 18.4 Native scheduling controls

Default worker and owner threads use `SCHED_OTHER`. The library does not implement EEVDF, replace Linux scheduling, load `sched_ext`, or require real-time privileges.

Optional thread affinity, nice values and utilization-clamp requests are explicit configuration. Their success, effective state and errors are reported. Utilization hints do not reserve CPU time. Linux priority configuration is applied to the intended threads, not assumed to be a process-wide change. [S15]

Real-time policies, CPU isolation, interrupt routing and privileged system-wide tuning are deployment extensions with separate evidence. They are not prerequisites for correctness and are not changed implicitly by library startup.

### 18.5 Parking and oversubscription

Workers use a bounded active check followed by a predicate-based park. They do not busy-wait for an assumed RAM latency. Wakeups target useful capacity and may be coalesced only with a proved predicate protocol.

The runtime accounts for CPU workers, I/O owners, retirement agents and management threads when assessing oversubscription. It does not create one I/O owner per logical CPU by default. Placement experiments include owner/worker sibling contention and available cores for external engine threads.

AVX-related frequency and thermal behavior is processor-specific. A vector batch-size policy must be justified on the supported processor profile. No universal downclock recovery time, vector/scalar pairing rule, or SMT speedup is assumed. [S14]

### 18.6 Ready-work selection

The reference CPU policy maintains bounded ready/deferred records by authorized service class, with owner-local queues and an explicit remote-publication path. Queue entries own lifetime guards. Claiming or stealing transfers that ownership once; work is not copied into an unaccounted overflow queue.

Class service uses positive configured weights and bounded rounds. Within a class, dependency-ready work is ranked by explicit deadline/priority and aging; a bounded rotating scan skips temporarily ineligible entries. Age/bypass limits eventually grant a legal request its accumulation and permit-service opportunity. Deadline ordering is a preference, not a hard earliest-deadline guarantee or a replacement for token/permit admission.

Control phases have reserved bounded service between application rounds. Locality and sibling compatibility may choose among equally serviceable work, but cannot indefinitely defeat aging. A worker validates the chosen item and acquires its complete active admission immediately before execution. Deferred work retains only lifetime resources and its progress notification.

## 19. Vector kernels and explicit memory pipelines

### 19.1 Finite tiles

Vector work is divided into finite tiles with bounded primitive work and declared access ranges. Tile size balances scheduling overhead, cache residency, fairness, cancellation response and outstanding memory pressure. A wall-clock budget can request yielding, but cannot interrupt an arbitrary running C++ instruction sequence.

Output ranges are disjoint or use an explicit reduction/synchronization protocol. False sharing is measured separately from logical overlap. Alignment and tail handling are validated for the actual acquired span, including slices supplied by I/O.

A VES kernel MUST NOT read past a completed slice into memory still owned for concurrent kernel receive. Being inside the same parent allocation does not grant access to the rest of that allocation.

### 19.2 AMAC-style state machines

The library adopts asynchronous memory-access chaining and independent-probe interleaving as ordinary explicit state machines. It does not require coroutine suspension. [S10, S11]

Each state slot records its current phase, protected references, next legal address and bounded primitive-work count. One step advances ready logical work, issues an optional safe prefetch, or yields a continuation. A batch interleaves multiple independent chains to expose memory-level parallelism.

There is no general software notification that an ordinary prefetched load has arrived in cache. A state becoming eligible again is a scheduling decision, not a hardware-ready event. The implementation uses bounded interleaving and measured step cost instead of spinning for a guessed miss duration.

State-slot count, retained nodes, hazard/epoch protection and successor frontier storage are bounded. Protection spans every yield that retains a pointer. A reclamation epoch kept open by suspended states is a memory-retention cost and is accounted for.

Potentially blocking or unbounded operations are identified before entering the protected step. They use an explicit supported boundary; a step cannot discover that it should yield only after making a blocking call.

### 19.3 Prefetch contract

Prefetch is an optional kernel-plan operation. The address expression must be valid to evaluate, its storage lifetime must be protected, and required producer publication must already be observed. Prefetch does not establish object lifetime or synchronize a data race.

The selected plan declares distance, target cache policy where supported, request count, locality expectations and write intent. Prefetch requests consume their modeled charge. Demand-only and prefetching variants have separate plans.

The baseline does not prefetch arbitrary addresses from an unprotected queue node. It does not issue another task's speculative prefetch before that task is admitted unless a separate admitted prefetch operation owns the lifetime and charge.

Over-prefetching can increase cache pollution, outstanding misses and memory traffic. Adaptive changes are bounded and evaluated against end-to-end performance, including work that waited for admission. [S10, S11]

### 19.4 Stores and publication

Temporal stores are the default. Non-temporal stores require a variant-specific benefit and a correct publication protocol. Every worker that issues non-temporal stores performs the required store fence and compiler ordering before publishing its own completion/status or releasing resources that permit output reuse.

A fence performed only by the last worker is insufficient for stores issued by other workers. C++ release/acquire publication is still required. Store fencing is not a storage-durability guarantee. Compiler transformations and generated code are checked for the supported toolchain. [S14, S16]

Packing, conversion and writeback costs belong to the segment plan. A store-policy switch after admission cannot introduce an uncharged staging buffer or extra full-array pass.

## 20. Memory preparation and reclamation

### 20.1 Arena states

An arena has `Reserved`, `Preparing`, `Ready`, `Closing`, `Released`, or `Failed` state. Preparation owns mapping, page population, requested locking, alignment and metadata setup. Useful work accepts only the required ready generation.

`Ready` records successful preparation at a point in time. It does not guarantee permanent residency, cache warmth, physical pinning, absence of copy-on-write, or zero future faults. A later policy change, mapping operation or kernel action can invalidate stronger assumptions.

### 20.2 Preparation policies

Configuration chooses ordinary page population, requested huge-page policy, optional locking, and strict versus best-effort handling. Preparation reports effective status and partial failures. A strict requirement that cannot be met fails before the arena is published for useful work.

Population for write access accounts for writable page instantiation where required. `madvise` population operations can fail after partial progress; the state machine retains enough ownership to unwind or report the result safely. `mlock` addresses residency obligations, not general device-registration identity or immutable physical addresses. [S17]

Transparent huge-page policy is distinct from observed huge-page backing. Collapse, compaction and mapping maintenance are excluded from protected hot paths. The implementation measures actual backing and fault behavior rather than assuming that a hint created huge pages. [S18]

### 20.3 Allocation discipline

Managed task/control pools, common small metadata, ready queues, timers and expected exit records are prepared before the relevant acceptance point. The managed `start` and admitted segment paths do not call the general heap allocator as an overflow fallback.

Scratch/output demand is reserved before input production can make progress depend on it. Temporary peaks include packing buffers, old/new generations, result captures, cancellation tombstones, receive fragments and external result leases.

A fixed-capacity arena does not automatically make every object allocation bounded: constructors and destructors can allocate or block. Such types are constrained or classified outside the protected profile.

### 20.4 Cache and layout policy

The default favors contiguous access, structure layouts matched to the actual kernel, bounded working sets, explicit alignment and separation of frequently written shared metadata. Padding is justified by measured false sharing and cache-line profile; it is not applied indiscriminately to every record.

The scheduler prefers recently used local data when it does not violate age/deadline fairness. Work stealing transfers ownership of a stable descriptor. It does not read a producer-owned mutable task body or retain stale queue addresses.

### 20.5 Memory-pressure interpretation

Page faults, reclaim/compaction events, resident-memory changes, allocator contention, cache misses and memory-controller pressure are distinct phenomena. PSI indicates stalled work under resource pressure; it is not a direct DRAM-bandwidth meter. CPU wall time minus running time is not a measurement of RAM access latency. [S19, S20]

The library reports which evidence caused a policy change. Missing PMU events or unavailable privileged telemetry are `unknown`, not zero. Hard accounting and lifetime correctness do not depend on telemetry availability.

## 21. Compiler-assisted task and dependency descriptions

### 21.1 Scope of automatic assistance

A Clang frontend extension may recognize task, kernel, resource-access and flow annotations. An LLVM analysis component may inspect generated code and emit cost hints. These components have different proof capabilities. [S21, S22]

The required runtime works without the compiler extension. Explicit C++ registration and flow descriptions provide the same semantic inputs. Compiler assistance removes repetition and diagnoses inconsistencies; it is not a mandatory custom language.

### 21.2 Annotation model

The annotation schema identifies stable task/kernel names, symbolic read/write regions, range parameters, ownership transfer, bounded expansion, allowed execution class, ISA variants, numerical policy and known blocking boundaries.

Generated code emits explicit sender/flow nodes only at declared asynchronous boundaries. It does not transform arbitrary ordinary C++ calls into asynchronous operations or reorder observable effects merely because a function contains vector instructions.

AST analysis can validate local declarations and call structure. Alias analysis and MemorySSA provide useful compiler evidence within their analysis scope. They do not prove global non-aliasing through unknown calls, foreign code, shared mutable state or runtime-dependent handles. Unknown effects require a conservative dependency or explicit validated contract.

### 21.3 Manifest and runtime binding

The emitted manifest records compiler/plugin version, source/code hash, target features, optimization flags, ABI, semantic access declarations, evidence level, cost-model version and supported runtime schema.

At graph instantiation, symbolic regions bind to real allocation IDs, generations and ranges. Checked arithmetic validates extent calculations. Overlap rules generate dependencies or reject invalid bindings. A static symbolic name is not proof that two runtime slices are disjoint.

A stale or incompatible manifest disables the optimization or rejects the protected dispatch before execution. It does not silently reuse old cost estimates as current proofs. Profile-guided data remains labeled as empirical and tied to the measured code/hardware configuration.

### 21.4 Required diagnostics

Compiler diagnostics cover undeclared side effects, unknown callees in a claimed pure task, alias ambiguity, cyclic dependencies, escaping borrows, unbounded expansion, unsupported ISA, incompatible numerical policy, and blocking operations inside a protected step.

The compiler cannot guarantee absence of all data races in arbitrary engine code. The trusted boundary includes manual contracts that the implementation cannot prove. Debug runtime range/generation checks and sanitizers validate that boundary where feasible.

No generated artifact creates implicit NUMA policy, coroutine machinery, kernel scheduler integration or an independent AVX thread pool.

## 22. I/O interface and result model

### 22.1 Provider and portable types

I/O operations are bound to resource ownership. A resource identifies its provider context and owner shard. A generic scheduler is not assumed to support every I/O operation.

The Linux module uses portable public value types and backend-private native structures. Buffers distinguish non-owning `const_buffer`/`mutable_buffer` descriptors from owning `memory::buffer_lease` and slices. Descriptor arrays are copied or retained under an explicit contract; copying descriptors does not extend borrowed payload lifetime.

File handles and network handles are cheap control references with generation identity. Lazy senders retain the required resource control. Explicit close invalidates future useful starts even if old handle copies remain.

### 22.2 Canonical results and errors

The library uses one effect model across generic I/O, files and networking:

```cpp
namespace sched_flow::io {
  enum class effect_state { none, confirmed_prefix, unknown };
  enum class stop_reason { none, requested, deadline, shutdown };
  enum class end_condition { none, end_of_stream };

  struct request_identity {
    std::uint64_t context_generation;
    std::uint32_t owner_index;
    std::uint64_t logical_id;
    std::uint64_t native_id; // zero when no native request is applicable
  };

  enum class operation_kind {
    open, close, read, write, sync_data, sync_all,
    connect, accept, receive, send, receive_datagram,
    send_datagram, shutdown_send, provider_management
  };

  struct io_error {
    std::error_code code;
    operation_kind operation;
    request_identity identity;
    std::uint64_t confirmed_bytes;
    effect_state effects;
    stop_reason stop;
  };

  struct transfer_result {
    std::uint64_t bytes;
    end_condition end;
  };

  struct owned_read_result {
    memory::buffer_lease buffer;
    std::uint64_t offset;
    std::uint64_t bytes;
    end_condition end;
  };
}
```

These identifiers are value identities, not encoded pointers or native descriptor numbers. Logical IDs are nonzero while valid. Before an identity counter wraps into a potentially live generation, the context drains/rekeys or rejects further acceptance. `native_id` identifies the relevant native request when an error needs that detail; a logical exact/all operation can have several such requests. The field representation is versioned with the ABI.

For `owned_read_result`, `offset` is the byte offset of the valid range within the returned lease, not the file position. Checked `offset + bytes` lies within the authorized lease extent. File position remains part of the request description. `read_owned_at` has read-some semantics; an exact owning variant must be named and constrained separately.

`none` asserts no operation effect under the provider's evidence. `confirmed_prefix` identifies a confirmed transferred prefix and asserts the provider's documented absence of additional transfer effects. `unknown` permits additional effects beyond the confirmed count. Zero confirmed bytes alone does not establish `none`.

Non-transfer operations use zero confirmed bytes and their own effect state: for example, an uncertain connect attempt is not described as an empty successful byte transfer. Errors preserve native cause, request identity and stop/deadline context without allocating a diagnostic string on the owner path.

Historical `io::failure`, `known_prefix`, and independent stream result spellings are removed or provided only as explicit compatibility adapters. They are not competing canonical contracts.

### 22.3 Mandatory sender families

| Namespace | Factory family | Successful result |
|---|---|---|
| `io` | `open_file` | Owning file handle |
| `io` | `read_some_at`, `write_some_at` | `transfer_result` |
| `io` | `read_exactly_at`, `write_all_at` | `transfer_result` with aggregate confirmed progress |
| `io` | `read_owned_at` | `owned_read_result` |
| `io` | `sync_data`, `sync_all` | Empty success for the selected durability fence |
| `io` | `close` | Empty success after safe resource closure |
| `net` | `make_tcp_socket`, `make_udp_socket`, `listen` | Owning socket or listener handle |
| `net` | `connect(socket, endpoint, options)` | Empty success; the supplied socket becomes established |
| `net` | `accept` | Accepted socket and mandatory peer endpoint in the baseline |
| `net` | `receive_some`, `send_some`, `receive_exactly`, `send_all` | Canonical transfer result |
| `net` | `send_owned(socket, const_buffer_lease, options)` | `transfer_result`; input ownership ends after required memory release |
| `net` | `receive_from` | Datagram bytes, peer, truncation and available original length |
| `net` | `send_to` | One datagram transfer result |
| `net` | `shutdown_send` | Empty success after ordered send-half closure |
| `net` | `open_receive_stream`, `next`, `close` | Stream control, optional owning chunk, safe socket closure |
| `net` | `open_accept_stream`, `next`, `close` | Listener stream, optional accepted connection, safe listener closure |

`memory::const_buffer_lease` grants immutable payload access while retaining its owner; mutable leases cannot be concurrently reused while an operation owns conflicting access. `send_owned` consumes its transferred lease and keeps it through safe standard-sender completion. A caller that needs independent continued ownership retains a separate permitted lease. Accept streams use one-shot accept under the mandatory bounded profile and expose one pending `next` consumer. They own the listener accept lane; concurrent raw accept is rejected. A new one-shot accept is posted only after its accepted-resource/event capacity is reserved. Accepted connections already delivered remain independently owned when the listener stream closes. Overloads differ only where the ownership/result contract is explicit. No arbitrary native ioctl escape hatch is part of this interface.

### 22.4 Factory, connect and start

Factories are lazy and own required option/path/endpoint metadata. They may throw when their documented captures allocate or copy. `connect` may fail before start while creating stable storage or adapting an environment.

`start` is `noexcept`, is called once, and does not wait for ordinary mailbox capacity, device credits or I/O completion. It either publishes through available bounded resources or produces a declared early terminal result. Post-start native/control storage comes from previously established pools/reservations.

For basic I/O operations, successful value completion occurs on the owning I/O agent, including zero-length success. The sender may advertise that value completion scheduler. Early error and stopped completion may occur on the initiating agent; it must not advertise unconditional scheduler affinity for those channels.

Resource close and runtime management senders have their separate placement contract. They do not inherit basic-I/O value affinity.

### 22.5 Scheduler and native result signatures

`schedule(io::scheduler)` posts an owner-ready record and completes with no value arguments. It does not issue a native NOP to obtain execution placement. Equality compares context identity, context generation and shard identity. Copies, comparison, swap and destruction are nonthrowing and safe for concurrent handle use.

Ordinary useful I/O senders declare their table's successful value, `set_error(io_error)`, and `set_stopped()` where precommit stop is supported. `connect`, synchronization and `shutdown_send` have empty successful completion. `close` has empty success and `io_error`, with no stopped channel. Error/stopped outcomes never claim an undocumented scheduler.

`accepted_socket` owns a socket plus its mandatory baseline peer endpoint. `received_chunk` owns a bounded list of immutable slices and a checked total length. A datagram result contains copied byte count, optional known original byte count, peer and truncation. Send results always use `end_condition::none`; only read/receive results report end.

The canonical generic names are `receive_from`/`send_to`, `open_receive_stream`/`open_accept_stream`, and `sync_data`/`sync_all`. Compatibility headers may forward the input draft's `receive_datagram`/`send_datagram`, `make_receive_stream`/`make_accept_stream`, and `sync_file(mode)` spellings without creating different semantics.

### 22.6 Options and authorization

Options contain a public service-class request, within-class priority, monotonic deadline, ordering key, explicit transfer flags, and ownership/buffer policy. Validation occurs before native commitment. The stop token comes from the receiver environment. The baseline uses explicit options for priority/deadline; arbitrary sender composition does not automatically propagate a deadline. Larger signed priority values request greater within-class admission preference and do not change native thread priority.

Public options cannot request internal Control or dependency-rescue capacity. Class escalation requires a context/scope capability. Flags that change ownership or native decoding select a named supported profile; arbitrary flag combinations are rejected.

## 23. I/O ownership, submission, and event-loop progress

### 23.1 Linux baseline

Amendment A3 replaces the Linux 6.12 qualification target with the native x86-64 host: release `7.3.6-arch1-2`, build `#1 SMP PREEMPT_DYNAMIC Sat, 28 Nov 2026 21:15:57 +0000`, and liburing `2.15`. The selected interface subset stays unchanged. A matching version does not establish support: run the applicable named tests on this tuple, check capabilities at runtime and reject mismatches. The backend manifest records the tested kernel build/patch identity, liburing version, features, opcode support and enabled optional profiles. Other kernel builds and optional profiles require their own qualification. The hardware fixtures, authorization requirements and frozen performance gates are unchanged.

Amendment A4 permits POLL, NET (including zero-copy receive), and DEVICE qualification in a virtual machine running the A3 kernel build and liburing version. Name the guest configuration, virtual device and driver in the evidence. A passing guest test suffices for the tested configuration; a physical fixture is not required. Exercise the provider through the guest kernel: for zero-copy receive verify delivery and release before reuse, and for DEVICE verify command and range authorization and effects on disposable virtual media. Model-only results and capability checks alone do not establish these behaviors. Record VM measurements as such. This changes the fixture requirement, not the performance gates or the coverage required by §28.

Amendment A6 confines the A3/A4 host and guest identities to qualification tests and their evidence. The library and its installed package must not require or embed that machine, kernel build, device path, serial, model or fixture geometry. Provider startup must check the capabilities required by the selected mode and honor any explicit caller pin against the running system. Exact-build validation of a named qualification run remains the responsibility of that run. Enabling a supported mode is not certification on an untested system. The private native DEVICE provider must require an explicitly authorized target, command and range and retain its target and release checks. The disposable-media harness must select and validate the actual fixture before authorizing any discard. The accepted POLL implementation may be integrated independently of the historical performance verdicts; those verdicts remain unchanged.

The owner creates and initializes its ring. The normal profile uses `SINGLE_ISSUER` and `DEFER_TASKRUN`, with disabled-then-enabled setup when needed for complete registration before exposure. It requires the selected no-drop completion capability. Mandatory operations are probed for the enabled service families.

Mandatory services include normal read/write, close, file synchronization, network send/receive/connect/accept, wake polling and cancellation where the enabled module requires them. Unsupported mandatory capability or denied ring creation fails initialization. There is no silent fallback to blocking reads or another event backend with different semantics.

The baseline excludes SQPOLL, IOPOLL, and success-CQE suppression. Those require separate profiles.

### 23.2 Ownership

Only the owner manipulates its ring's SQ, CQ, registered file/buffer tables and provided-buffer publication ledger. Remote threads publish commands and lossless control notifications. File/socket assignment remains stable until a specifically supported quiescent transfer.

Public operation state, logical I/O state, native request state, cancellation state and buffer owner are separate objects when their lifetimes differ. `user_data` refers to a live, validated identity; stale or malformed identities are detected before dereferencing recycled state.

### 23.3 Command publication

The baseline mailbox is a bounded-record MPSC structure with no producer reservation hole that can indefinitely hide later publications. An intrusive prepend/detach/reverse design is acceptable. Owner consumption follows completed publication order; an older detached batch's remainder precedes a newly detached batch for ordered commands.

Records are fully initialized before release publication. The owner acquires before use. After publishing, the producer performs no further operation-state access that conflicts with possible inline/rapid completion.

A publication guard participates in root/resource closure. Closing waits for guards that already won acceptance. A producer that loses acceptance owns and retires its unpublished record. A stop callback can record stop before the owner adopts the command; adoption later observes it.

Lock-free publication is not automatically wait-free. Any promised bounded initiation profile must provide its own bounded attempt/deferral or rejection protocol. No global latency claim is inferred from a CAS loop.

### 23.4 Wakeup protocol

The baseline uses a nonblocking close-on-exec eventfd or an equivalently specified notifier. Every remote publication signals it until a separately proved coalescing protocol is enabled.

A notifier publisher holds an independent lifetime guard. `EAGAIN` means a pending notification already exists; `EINTR` is retried under the defined syscall rule. Other notification failures enter the provider's control-failure policy. A notifier descriptor cannot be closed while a publisher might still use it.

Before blocking, the owner ensures the wake poll is active and rechecks work predicates after draining/rearming the notifier. Notification coalescing must close the publish-versus-park race; a convenient atomic flag alone is insufficient.

### 23.5 Owner loop

Each loop iteration gives bounded service to control, command adoption, CQ processing, deadlines, buffer returns, admission, SQ submission, deferred kernel progress and completion delivery. The ordering may be tuned, but no category with pending progress obligations can starve behind an unlimited stream of another category.

With `DEFER_TASKRUN`, peeking CQ memory and ordinary submission are insufficient as the only progress mechanism. The owner performs the required `GETEVENTS` progress, for example through the appropriate liburing operation, even under continuous local work. This also participates in overflow-event flushing. [S23]

The normal wait requests one completion or a nearest relevant deadline. It does not intentionally wait for a large batch before delivering available work. Optional minimum-wait batching requires explicit latency bounds and separate measurement.

Phase budgets bound cooperative userspace processing. They cannot bound an arbitrary receiver, a descheduled owner, or the duration of a kernel entry. Heavy application callbacks must cross an explicit CPU boundary.

### 23.6 Completion delivery

The owner copies required CQE fields before advancing the CQ. It decodes the event family before interpreting result fields. For ordinary operation results, negative `res` supplies the negated native error; thread-local `errno` is not used to decode a CQE. It updates independent native/lifetime state before invoking any external receiver.

Completions are not skipped in the CQ to favor a high-priority task. Scheduling policy operates after safe event adoption. Stop, close, buffer return and mandatory terminal bookkeeping remain serviceable when every ordinary application queue is full.

## 24. Native event retirement and I/O admission

### 24.1 Submission state

The provider distinguishes command publication, owner adoption, native request admission, SQE commitment, kernel-visible submission, transfer result and final retirement. These are not one event.

The conservative native commit point is the owner committing an SQE for submission, even before a later enter call establishes kernel visibility. Dispatch to a blocking management operation is an equivalent commitment for that operation.

Once the baseline commits an SQE, it submits and retires that request. A later stop cannot abandon the slot or replace it with a NOP without a separately proved rollback profile. Obtaining an SQ slot is not obtaining an active-request credit. A partially successful submission retains all published records and buffer ownership. A syscall error does not supply individual target results and does not authorize replay. The owner tracks which prepared SQEs remain pending and submits them without duplication.

### 24.2 Request-family retirement

Every enabled request family defines its event grammar and final-release condition. The decoder tests event kind before interpreting `res` or flags. A target result, cancellation result, timeout result and zero-copy notification cannot share an ambiguous interpretation.

The request identity remains live until every event capable of referencing it has retired. An independent tombstone may preserve identity after the public operation completes, provided no late event can access that operation or its released payload.

Suppressed success CQEs are excluded from the baseline because they remove ordinary per-request retirement evidence. Linked operations do not waive independent ownership or completion obligations.

### 24.3 Admission accounts

The provider maintains separate bounds for command records, logical operations, native requests, SQ occupancy, device operations, active device bytes, retained payloads, receive capacity, fragments, accepted connections, zero-copy memory retention, timer records and delivery records.

Shared storage-device groups aggregate credits across rings. A shard cannot assume it owns the whole configured device allowance. The group transaction is all-or-none and nonblocking. Losing admission retains only legal lifetime resources and waits for a release notification.

Persistent receive is not charged as a finite device request holding an ordinary storage-operation permit for the lifetime of a connection. It uses explicit persistent-request, connection, offered-buffer and event-capacity accounts.

### 24.4 Fairness

Public I/O classes use configured weighted deficit/round-robin service with bounded within-class priority ordering. FIFO ordering keys apply where the resource contract requires them. Submission ordering is not a guarantee of physical device service order.

Aging only currently eligible requests is insufficient. A large legal request can remain ineligible because small requests consume every released byte permit. After a configured age/bypass bound, a capacity-release turn prevents younger conflicting admissions until the complete request fits. It holds no partial active permits. Existing finite requests, unrelated work and control processing continue.

A request larger than every legal capacity is split, explicitly routed or rejected. No fairness rule waits forever for an impossible fit.

### 24.5 CQ pressure and failure

Capacity estimates include ordinary results, cancel/timeout records, notifications, wake/control events and bounded bursts. A multishot request does not have a finite lifetime CQE count merely because the number of active requests is bounded.

On CQ pressure/overflow, the owner reduces useful admission and continues CQ draining and explicit kernel progress. The no-drop capability is not permission to stop progress indefinitely.

Confirmed completion loss, impossible event identity, irreconcilable accounting, or loss of the only safe retirement path triggers the configured fatal provider policy. The baseline emits a bounded diagnostic and terminates. It does not error-complete a borrowed-buffer operation while the kernel might still access that buffer. Ordinary I/O errors such as disconnection or storage exhaustion remain recoverable operation errors.

## 25. File operations and durability

### 25.1 Positional transfers

The baseline file API uses explicit nonnegative offsets representable by the native interface. Offset-plus-length arithmetic and every native per-request length conversion are checked. Exact/all operations split into legal native suffix lengths; datagrams cannot use that splitting to change message boundaries. A sentinel that means “use and update current file position” is not accepted. Positional write handles reject incompatible append mode.

`some` transfers may complete with a positive short count. A nonempty read returning zero indicates end of stream/file. A nonempty write returning zero is a no-progress error. A zero-length operation completes successfully on the owner without issuing a native transfer, subject to its precommit stop arbitration.

`read_exactly_at` and `write_all_at` retain one logical operation across suffix requests. They advance only the confirmed prefix, validate the new offset and remaining size, and check stop/deadline before each next commitment. They never replay a completed prefix. Incomplete completion reports aggregate confirmed progress and effect certainty. A zero read before an exact operation reaches its requested total reports `unexpected_eof`, not successful exact completion. A positive short `some` result alone does not assert EOF.

### 25.2 Ordering and range conflicts

The resource control serializes overlapping write/write and read/write ranges according to its declared ordering policy. Independent read/read ranges may proceed concurrently. A logical exact/all operation retains its ordering ownership over its suffixes.

The guarantee covers operations that share the same library resource control. External descriptor aliases, independent opens, other processes and memory mappings require an additional application coordination contract. The provider does not infer a process-wide file lock from one handle.

### 25.3 Direct I/O

Direct I/O validates address, offset and length alignment using reported alignment capability where available, including the relevant `statx` result mask. It does not assume a universal 4096-byte rule. Unknown strict requirements cause rejection or select a previously validated profile before any effect.

A short result that leaves an invalidly aligned suffix produces an explicit incomplete-transfer error. The baseline does not perform hidden read-modify-write or mix buffered and direct access to finish that suffix. A failed direct write may leave unknown effects beyond its confirmed prefix. [S24]

Overlapping buffered/direct accesses are prohibited within the resource policy. Fork interaction with private mappings used by outstanding direct I/O is outside the baseline; supported deployments must avoid it or supply a separately validated ownership design.

Registered buffers retain independent ownership and registration lifetimes. “Fixed buffer” does not validate file alignment or authorize access outside the registered region.

### 25.4 File-local durability fence

`sync_data` and `sync_all` create file-local durability epochs ordered by owner acceptance sequence. A fence covers all earlier accepted logical writes on that resource, including writes still waiting for native admission. Later writes remain held until the fence becomes terminal; they cannot enter the covered interval by racing a partial suffix.

The fence waits for its covered writes to finish, then issues the selected native synchronization operation. Reads continue where range rules permit. A ring-wide drain is not used as a substitute on a ring that also owns unrelated or persistent work.

The file control retains a bounded aggregate of earlier accepted write failures even after their operation states are destroyed. On covered failure, the baseline skips the native synchronization request, completes the failed epoch and releases its fence without waiting for a CQE that will never exist. The failure remains sticky in the file control across later epochs until explicit repair/reopen. A later synchronization success cannot prove that the failed write's intended data became durable. A positive short `write_some` is complete under its own contract; unmet exact/all requirements and failed operations supply incomplete-write failures.

Shared synchronization waiters retain an independent epoch record. Cancelling one waiter does not cancel the underlying synchronization needed by others. All terminal paths preserve epoch ownership and error attribution.

### 25.5 Durability limits

Transfer completion is distinct from file-data synchronization. File synchronization is distinct from durable namespace publication. Creating or renaming an asset may require a separate directory/namespace durability protocol outside the basic file-transfer API. Closing a file is not a durability guarantee.

Optional read coalescing preserves each logical request's range, progress, stop/deadline and lifetime contract. Write coalescing is excluded from the baseline because it complicates effect and durability attribution.

## 26. Sockets and network operation lanes

### 26.1 Portable endpoint values

IPv4 and IPv6 values use fixed-width octet arrays, explicit IPv6 scope identifiers and numeric port values. Public layout does not depend on native `sockaddr` representation. Parsing, formatting, equality and hashing have specified value semantics. Native conversion checks length and family and does not type-pun unrelated public structures. [S12]

A TCP socket has created, connecting, established, send-half-closed, closing and closed states. A failed connect is not reused for another connection attempt; it is closed and replaced. A listener has separate setup/accept/closing states.

### 26.2 Direction lanes

The baseline permits a bounded queue of pending operations in each TCP direction and at most one active ordinary transfer request per direction. Receive and send can proceed independently. A logical exact/all transfer retains its lane over partial suffixes.

A persistent receive stream owns the receive lane for its lifetime. Concurrent raw receive is rejected as a mode conflict. Switching modes requires an explicit quiescent transition; it is not inferred from a temporary absence of a pending `next()`.

Send operations suppress process-wide SIGPIPE through the supported per-operation mechanism. A positive send result means local acceptance, not remote application receipt. Nonempty zero-progress send is an error. Read zero indicates TCP EOF when the offered destination capacity was positive. A zero receive before `receive_exactly` reaches its requested total reports `unexpected_eof` with aggregate confirmed progress. A valid positive short `receive_some` succeeds without inferring EOF.

### 26.3 Readiness and half-close

A readiness-related `EAGAIN` does not cause a tight retry loop. The completed request retires, and a supported poll/retry sequence owns the same logical lane. The original stop/deadline remains applicable.

`shutdown_send` is ordered after previously accepted sends. It rejects later useful sends after its ordering transition while preserving receive operation. It does not imply peer acknowledgement of earlier application messages.

### 26.4 Datagram boundaries

One datagram receive produces one message result with copied byte count, peer endpoint, truncation status and original length when the provider can establish it. A zero-length datagram is a valid message, not EOF.

The provider does not concatenate datagrams into a stream or split one logical send into several datagrams to satisfy a byte-budget limit. An oversized datagram is rejected or reports the native error with its effect contract.

### 26.5 Accept and setup

Mandatory accept is one-shot. Before posting it, the provider reserves an accepted-resource control and cleanup record. Every returned descriptor is adopted or safely closed. Baseline accept returns peer metadata from request-owned stable output or a safely completed lookup.

Potentially blocking setup/metadata operations use supported asynchronous interfaces or the bounded management service. A direct descriptor index is never passed to an ordinary syscall as if it were a process descriptor. Socket options required for the resource contract are established before publishing the usable handle.

## 27. Receive streams and provided buffers

### 27.1 Stream/consumer split

A receive stream owns its receive-lane and native-request state. The mandatory implementation uses bounded one-shot receive when multishot is disabled; optional multishot changes the backend, not the public stream/consumer contract. `next(stream)` is an ordinary one-shot sender. The baseline permits one pending consumer. Its success is an optional owning chunk: an empty optional means clean end.

Stopping a pending `next` detaches that consumer if it wins before data delivery. It does not cancel the stream or discard queued TCP bytes. A data-delivery commitment that wins against consumer stop preserves the bytes. Previous chunk leases may remain alive while another `next` starts.

Queued data is delivered before a stored terminal error unless the application explicitly closes the stream under its discard policy. Once queued data is exhausted, repeated `next` observes the stored terminal condition. No silent loss is used to regain receive capacity. `close(receive_stream)` closes its underlying socket after safe retirement; it does not discard prefetched bytes and silently restore raw receiving. A future receive-lane relinquishment API would need a separate lossless handback contract. `close(accept_stream)` closes its listener and retires queued unadopted accepts, while preserving independently delivered connections.

### 27.2 Ordinary provided-buffer publication

A publication records owner/ring, buffer group, 16-bit native buffer ID, original base, capacity, allocation generation and publication state. At most one live publication uses the same ring/group/buffer-ID tuple.

The CQE carries a buffer ID, not the application's generation. Reusing the ID before every event and consumer/kernel access from its old publication ends is forbidden. Generation checking in a private table does not make early reuse safe.

Every offered receive entry has positive checked capacity within native limits. Selected-buffer metadata is validated even for zero or negative results where flags report a selected buffer. An impossible ID, byte count or ownership transition enters the integrity-failure policy before producing a lease.

The baseline reserves an event/delivery record for each offered ordinary buffer and retains the corresponding credit until its consumer/reuse obligation ends. A shared pool supplies aggregate capacity, not a strict per-connection entitlement.

### 27.3 Multishot receive

The selected multishot receive profile follows its required zero/null direct-buffer arguments and provided-buffer selection. Incompatible flags such as `MSG_WAITALL` are rejected.

Every CQE is inspected for request-lifetime `F_MORE`. A positive final result still contains data that must be delivered. Absence of `F_MORE` ends that request regardless of positive or negative `res`. Rearming occurs only after the prior request retires.

TCP zero with positive offered capacity is EOF. Buffer exhaustion pauses until capacity exists; it does not immediately spin on rearm. If the provider cannot preserve already received TCP bytes within its declared bounded policy, it fails and closes the stream rather than silently dropping data. [S25]

### 27.4 Incremental provided buffers

The optional incremental profile keeps a private original base, original capacity and publication-scoped consumed cursor. Kernel-updated shared entries are not used to reconstruct original ownership.

Request continuation (`F_MORE`) and buffer continuation (`F_BUF_MORE`) are independent. A final request event does not by itself release a partly consumed buffer. Reuse requires the native buffer-release condition and retirement of every slice lease. If a buffer remains offered when requests end, controlled group drain/unregistration establishes release before reuse.

A slice lease grants access only to its completed range. The kernel may still write the remainder. CPU/VES tail loads must respect that exact range, including masked or scalar handling as needed.

The selected incremental profile prohibits `IOSQE_ASYNC`. It also excludes receive bundles, UDP, and multishot `recvmsg` without a separate validated decoder. These are explicit compatibility restrictions, not tuning hints. [S26]

### 27.5 Fragment bounds

Payload capacity does not bound fragment metadata. Incremental receive can produce many short slices from one buffer. The runtime has a separate fragment account and an explicit exhaustion policy.

A lossless worst-case claim reserves enough fragment records for the maximum permitted number of still possible positive-length completions, plus existing retained fragments. One record per still-offered byte is a conservative byte-granularity upper bound when each positive completion advances by at least one byte.

A practical smaller bound may instead specify that exhaustion fails/closes the connection. In that case the owner continues required cursor/event retirement without allocating more records, preserves existing leases, and does not expose unowned bytes. The profile must state which guarantee it makes.

## 28. Optional io_uring feature profiles

### 28.1 Capability isolation

Each optional feature has an explicit enable flag, build/interface requirements, runtime probe, tested-version identity, accounting changes, event decoder, failure fallback and conformance cases. Unknown capability is disabled. A probe that shows an opcode exists is not proof that every flag combination has the required behavior.

Fallback is chosen before native commitment, or after a specifically documented no-effects failure and complete retirement. The provider never retries a possibly effectful request through another backend merely because the first result is inconvenient.

### 28.2 Feature requirements

| Feature | Additional requirements |
|---|---|
| Fixed files | Ring-local indices, stable resource controls, generation-safe registration/update/close |
| Fixed buffers | Region bounds, registration lifetime, independent application access ownership |
| Multishot receive | Final-event decoder, persistent-state ownership and bounded delivery capacity |
| Incremental receive | Publication cursor, independent fragment budget and selected flag exclusions |
| Receive bundles | Publication-order decoding across multiple buffers and partial final buffer |
| Send bundles | Finite socket-exclusive batch and exact-version result/final-event proof |
| Zero-copy send | Separate transfer and memory-release barriers, notification capacity |
| Direct multishot accept | Bounded installation/cleanup generations, finite-batch baseline |
| Buffer-table cloning | Whole-table cloning into an empty destination and shared registration lifetime |
| Minimum-wait batching | Explicit latency/throughput policy and supported interface checks |
| SQPOLL | Separate ownership, CPU-use and shutdown profile |
| IOPOLL | Dedicated storage profile and normal companion control/durability service |
| Hardware zero-copy receive | Explicit NIC/kernel/device configuration and a distinct provider profile |
| Discard/device commands | Explicit capability/range authorization; no generic ioctl bypass |

### 28.3 Bundles

Receive-bundle decoding follows the offered publication order starting from the reported first buffer ID. It does not assume consecutive numeric IDs. It handles ring wrap, multiple fully consumed buffers, and a partial final buffer. Scatter output uses bounded metadata.

Send bundles remain disabled without exact-version evidence for continuation/final flags and ownership. Their batch is finite, socket-exclusive and frozen after publication. New buffers are not appended while the batch is active. The decoder maps confirmed bytes back to logical sends, preserves an incomplete suffix and releases selected/unselected buffers under the proved event grammar.

A shorthand manual statement about one CQE does not override the validated request-lifetime protocol. [S27]

### 28.4 Zero-copy send

The decoder checks notification kind before interpreting result. A normal result establishes transfer progress. If it carries `F_MORE`, a later notification is required before payload memory can be reused, including when the result reports an error. Notification `res` is not additional transferred bytes. [S28]

The provider distinguishes a transfer-order barrier from a memory-retirement barrier. Later sends may become eligible after prior bytes have been accepted in order, while prior payload notifications remain pending. Public completion for both borrowed-buffer and ordinary owning-send operations waits until reuse is safe. Any future early-result owning API requires a separately named contract and independent notification ownership; it is not an implicit optimization of these senders.

A logical all-send operation that has multiple suffix requests with pending notifications reserves bounded independent request records and counts every outstanding release obligation. Cancellation drains them all. Device activity permits can return at their execution boundary; retained-memory and notification accounts remain held as necessary.

Zero-copy is selected by a measured profile and explicit ownership suitability. There is no universal message-size threshold that makes it beneficial.

### 28.5 Direct multishot accept and cloning

An ordinary multishot accept can create new descriptor obligations while cancellation is pending. Optional direct multishot accept therefore uses a validated bound on overlapping slot generations or finite acceptance batches that do not recycle their slot allocation range until all relevant events retire. A bounded slot count alone does not bound arbitrarily recycled cleanup generations.

Multishot peer-address output cannot be treated as stable per-connection storage. The optional result obtains peer metadata after adoption or explicitly exposes its absence under that distinct API contract. [S29]

The selected buffer-cloning profile clones a whole table into an empty destination under the interface's shared-address-space/accounting conditions. Later subset/replacement fields are not imported. Cloning shares registration obligations; it does not grant conflicting read/write ownership. [S30]

### 28.6 Polling and management limits

SQPOLL and IOPOLL do not inherit the normal-ring progress assumptions automatically. IOPOLL storage rings require a companion normal service for unsupported control, cancellation, close or durability operations. Supported combinations are enumerated and tested.

In the opt-in FILE minimum-wait mode with separate issuers, control and stop intent must be adopted independently of the data issuer's batch wait. For an already committed FILE operation, the data issuer may enqueue native cancellation on its next turn after that wait. A pending stop must not be postponed by starting another batch wait. The configured wait duration is not a wall-clock bound on kernel completion or dispatch. Keep the target, buffers, cancellation record and close obligation until their respective retirement conditions in §29 are met. Document the effective mode, issuer costs, and the distinction between intent adoption, cancel submission and target outcome. Ordinary FILE behavior remains unchanged.

The backend configures and reports appropriate io-wq limits where supported, distinguishing work classes as required. It does not set `IOSQE_ASYNC` on every operation. Kernel worker usage remains part of observed system interference even when it is outside the library's CPU worker count.

## 29. I/O stop, deadlines, resource close, and failures

### 29.1 Stop result policy

The selected Linux provider uses this conservative table:

| State at arbitration | Outcome |
|---|---|
| External stop wins before native/management commitment | `set_stopped()`; no committed I/O effect |
| Deadline expires before commitment | `io_error` with deadline reason and no effect |
| Complete logical success or a valid `some` result wins after commitment | Preserve that success; a prefix or early EOF does not satisfy an unmet exact/all request |
| Incomplete cancellation after commitment | `io_error` with confirmed progress and effect certainty, even if confirmed bytes are zero |
| Partial exact/all transfer then stop/expiry/error | `io_error` with aggregate confirmed prefix and appropriate uncertainty |
| Pending stream consumer stop before delivery | Stopped consumer; persistent stream remains independently owned |

This is a provider policy, not a requirement imposed by P2300 on all senders. A stopped completion from a generic composed operation does not inherit the provider's no-effect interpretation.

### 29.2 Native cancellation

Cancellation has its own request identity and record. Its CQE never substitutes for the target's result or memory-release protocol. A zero cancellation result, `ENOENT`, or `EALREADY` is interpreted according to that control operation, not as permission to free the target. [S31]

At most one cancellation attempt is active for a target under the baseline. Retry rules are bounded and event-driven. Target identity reuse waits for every outstanding cancellation reference; an independent tombstone can outlive public completion when safe.

A stop callback records flags and signals the owner through guaranteed control capacity. It does not need an ordinary command slot. Deadline records are stable, monotonic and removed before completion. Native linked timeouts, if enabled, use separate event identity and exact retirement accounting.

### 29.3 Close contract

`close(resource)` is lazy. Once started, it masks external stop and establishes or joins one irrevocable cleanup obligation. Concurrent closes share the same resource transition. A resource's cleanup record is reserved when the resource control is created, independent of application mailbox capacity.

A close waiter uses stable operation-owned or pre-reserved management storage and reserves its management waiter/delivery quota before start, normally at connection. An embedded node alone does not exempt accepted metadata from its bound. Once started, the barrier has no capacity-failure registration path. Capacity exhaustion cannot cause an already started close barrier to report success or safe release prematurely. Managed `with_resource` release pre-reserves all required waiter/delivery capacity. A construction/connection failure before start has no close-barrier meaning.

Already retired tombstone controls can complete close inline after owner exit. Therefore close advertises no unconditional completion scheduler. It is a management sender, even when its ordinary path completes on an I/O owner.

Close stops new useful operations, retires/cancels accepted operations under policy, waits for actual native access release, closes the native resource and resolves all close waiters. An error is delivered only after borrowed-operation safety is established and remaining resource ownership is explicitly held by a recovery owner where needed. An attempted failed cleanup is not recorded as successful reclamation.

### 29.4 Descriptor-specific rules

Ordinary descriptors and direct descriptors have distinct close protocols. Direct close uses the appropriate helper without adding the ordinary fixed-file flag. Ordinary numeric-descriptor close errors do not authorize a blind retry that could close a newly reused descriptor. [S32]

Last public-handle destruction is nonblocking. It transfers or records cleanup using the resource's preexisting control. It does not allocate a cleanup task from an exhausted ordinary pool. Lazy senders that retain the control preserve its lifetime but do not override explicit closure.

### 29.5 Error taxonomy and recovery

Expected resource exhaustion, invalid flags, invalid alignment, timeout, cancellation, EOF, connection failure and native I/O errors have typed operation results. Unsupported mandatory capabilities are initialization/configuration errors. Receiver exceptions, impossible native events and broken ownership/accounting are contract or provider-integrity failures.

No ordinary error response claims rollback. Retrying effectful operations requires operation-specific idempotence or explicit application reconciliation. Diagnostic strings are produced off the protected owner path from stored structured fields.

## 30. Cross-domain handoff and effect preservation

### 30.1 Ordinary composition

Core `continues_on` retains its selected semantics. A successful I/O result can be replaced by a later scheduling failure. That failure does not establish that the read/write/send never happened and does not authorize retry.

The provider releases native resources independently of whether a subsequent CPU continuation runs. Buffer return, socket cleanup and native retirement cannot require successful publication to a full ordinary CPU queue.

A successful I/O value remains associated with the I/O owner until an explicit transition. The library MUST NOT silently run all I/O continuations on TS while advertising the I/O owner as their value completion resource.

### 30.2 Outcome-preserving delivery adaptor

The project provides:

```cpp
sched_flow::ext::deliver_on_preserving(source, target_scheduler)
```

This adaptor reserves independent typed source-outcome packet storage before starting the source. The packet distinguishes each successful alternative, each error alternative and stopped. Successful/error payloads are constructed in place in owned decayed storage. A nonthrowing owning handle transfers the packet into a delivery error without moving the stored payloads; packet lifetime and retained-memory accounting survive destruction of the adaptor operation state. This changes reference delivery deliberately and is documented in its signatures.

For the strong preserving overload, construction of every captured payload from its actual completion argument must be nonthrowing. Borrowed references require an explicit owning lease or a separately named weaker adaptor. Built-in I/O results and canonical errors are designed to meet the strong ownership-transfer contract.

The adaptor connects its delivery scheduling operation before starting the source. It captures the source outcome, then starts delivery while masking downstream external stop for that delivery obligation. External stop still reaches the source under its normal contract.

On successful delivery scheduling, the adaptor forwards the stored source outcome on the target resource. On scheduling error or independent scheduler stop, it sends a typed `delivery_error` that owns both the source-outcome packet and a normalized delivery cause. A cause-capture exception uses an independent exception slot and does not move or destroy the source packet. The delivery-error envelope and its cause ownership also have nonthrowing transfer; a cause that cannot satisfy that requirement is represented by independently owned cause storage or the declared exception fallback.

The signatures contain the normalized source channels plus the typed delivery-error alternative. An error-completion scheduler is not advertised unconditionally because delivery can fail before target execution. Every path releases or transfers owned payloads exactly once.

### 30.3 Managed handoff reservations

A managed flow can reserve the next stage's CPU queue/frontier record and output promise before upstream I/O commits. That reservation prevents the particular handoff-record exhaustion it covers. It does not reserve CPU execution permits, guarantee a deadline, or make arbitrary target shutdown impossible.

The accepted-flow descendant capability keeps the target resource available during coordinated drain. On cancellation, native results still retire safely and their stored outcome follows the specified delivery/discard path.

A pipeline-demand lease limits the number/capacity of upstream results that can be retained before downstream processing. It is returned at the declared release point, normally after consumer processing releases its input, rather than at the earlier CQE.

### 30.4 Combined pressure control

CPU modeled traffic, device outstanding bytes, retained memory and queue age remain separate controls. A common policy snapshot may reduce new I/O depth when downstream CPU/storage pressure rises, or reduce background CPU memory traffic when latency worsens.

The controller must not claim that CPU segment tokens account for kernel copies, DMA, io-wq activity, external processes or all physical memory traffic. Cross-domain optimization uses measured evidence while preserving separate authoritative accounting.

## 31. Coordinated shutdown and surviving values

### 31.1 Closure gates

| Gate/authority | Meaning |
|---|---|
| Runtime root gate | Accept or reject unrelated new flows |
| Scope association gate | Accept or reject new public scope associations |
| Accepted descendant capability | Permit only bounded accepted continuation/cleanup |
| CPU/I/O application gate | Accept useful work for that execution resource |
| Control/retirement path | Finish already owned runtime/native obligations |
| Arena online-return gate | Choose owner-mediated or independent offline return |

These gates close at different times. Sealing roots does not immediately close both execution resources. A descendant capability cannot reopen a closed public scope.

### 31.2 Required shutdown sequence

1. **Seal external roots.** Atomically record drain/cancel mode, reject new roots, and let pre-seal publication guards expose or retire their records. `request_shutdown` only records/notifies; it does not block or synchronously run unbounded callback chains.
2. **Preserve accepted rights.** Keep CPU workers, I/O owners, timers, delivery, retirement and cleanup services available for accepted bounded frontiers.
3. **Apply the mode.** Drain mode permits finite accepted useful descendants. Cancel mode requests cooperative cancellation and prevents new useful advancement under each operation's contract. Both retain cleanup rights.
4. **Stop persistent production.** Stop rearming streams/listeners and retire their native requests according to their final-event rules.
5. **Drain both domains concurrently.** Continue CPU exits, native completions, cancellation results, zero-copy notifications, callbacks, management results, grant settlement and buffer returns.
6. **Finish accepted cleanup.** Destroy dependent use states before invalidating their resources. Run pre-reserved release/close paths while required execution resources remain available.
7. **Establish flow quiescence.** Finish started-operation obligations, child destruction, scope callback tails and accepted handoffs. Independently retained result values may remain.
8. **Retire execution resources.** Close individual application gates, finish context-owned timers/native controls, close descriptors, and unregister tables only after the access conditions permit it.
9. **Detach arena returns.** Close online-return gates and join their in-flight publishers. Future result-lease returns use an independent owner and cannot reference a ring, exited worker or closed notifier.
10. **Publish execution quiescence and join.** Release eligible management waiters, let context-owned agents exit, and join them from an external coordinator. Arena reclamation follows its separate lifetime.

A failure or timeout does not skip native retirement. Unfinished owners remain alive, and diagnostics identify outstanding obligations. The protocol is conditionally live when user code, callbacks and native requests eventually return/release; it does not force termination of nonreturning code.

### 31.3 Management waiters and self-dependency

Runtime quiescence waiters have independent coordination lifetime and do not enter the count they await. A registration failure before a waiter becomes valid reports no proof of quiescence. Successful runtime-quiescence completion establishes the defined execution boundary, not arena reclamation or completed thread joins.

An accepted flow MUST NOT await its own runtime's overall quiescence while its association contributes to that count. A scope-associated operation similarly cannot wait for the scope join that requires its own association to retire. These are dependency cycles even when the waits are asynchronous.

Blocking `join` is prohibited on every agent needed by the protocol. The API diagnoses identifiable misuse and documents the precondition for external callers.

### 31.4 Independent storage lifetime

The library distinguishes:

- **Execution quiescence:** no accepted work, receiver obligations, native accesses or control callbacks need the execution resources.
- **Thread joining:** context-owned agents have exited and have been joined.
- **Arena reclamation:** all retained result leases and registration/reuse obligations have ended and mappings can be released.

A result lease may survive the first two. Its independent arena/account owner remains valid and uses an offline return path. The root accounting control outlives the runtime object when needed to release that lease's charge.

Protected configuration requires an explicit `memory::reclamation_domain`. The baseline external-maintenance mode records returns in preexisting arena metadata; the application drains/reclaims on an external maintenance thread. An optional independent maintenance-service mode owns its separately configured agent. Neither mode implicitly unmaps on the releasing TS worker.

The reclamation-domain owner must remain available until every attached arena is retired. Its destruction/join contract is separate from runtime joining. There is no hidden process-global reclamation thread or implicit dependence on an already destroyed runtime.

### 31.5 Ring and notifier teardown

The owner drains all required targets, cancel/timer records, notifications, worker results and persistent sources before normal ring teardown. Ring close/unmapping alone is not the normal proof that application buffers can be reused. [S33]

After online-return and command publication gates are sealed, the owner atomically seals acquisition of new notifier references. It waits for every existing notifier guard, including stop callbacks, retirement acknowledgements, failed-publication paths and returns. Post-seal acquisition uses a safe rejection/offline path. The owner then retires wake polling and its required native events, destroys the ring and closes the notifier. Surviving leases are already detached. No late producer can signal a recycled file descriptor.

## 32. Optional transport services

### 32.1 Scope

TRANSPORT is a project binding informed by transport-services work and RFC 9621–9623. It is not a claim that the selected C++ paper proposals define a finished standardized networking API. [S12, S13]

A preconnection owns a snapshot of endpoint selectors, security settings and transport properties. Selectors identify host/address, service/port and interface choices without contradictory duplicates. Unknown hard requirements cause failure before an ineligible connection is selected.

Properties distinguish require, prefer, no preference, avoid and prohibit. Hard requirements filter candidates before preferences rank them. The result reports selected/effective properties and unsupported optional preferences.

### 32.2 Establishment and racing

The profile supplies resolve, initiate, listener/accept and explicitly supported rendezvous facilities. Unsupported capability is a typed error, not a blocking fallback.

Connection selection chooses the first eligible fully handshaken success. A single candidate failure does not win the race. Attempts continue within configured concurrency, count and time bounds. Failure occurs when no eligible attempt remains or the governing stop/deadline wins.

After a winner, losing successful or pending attempts are closed/cancelled and drained. Application data is not automatically replayed across candidates. This algorithm is distinct from core first-terminal `when_any`.

### 32.3 Security and messages

The Internet transport default requires an authenticated secure configuration. Plaintext or opportunistic security is explicit. Security failure cannot silently downgrade the connection. Established protocol/security providers implement cryptography; the execution library does not invent a cryptographic stack.

Early data requires explicit replay permission and application policy. Local send acceptance is not remote processing acknowledgement.

Message results own buffer leases and bounded fragment metadata. Nonzero message IDs are unique among active messages; offsets advance monotonically within a message. Clean stream end uses the documented empty end event and is distinct from an incomplete framed message, which produces a framing error.

Maximum message size, frame size, queued bytes, fragment count and expiration behavior are explicit. Expiration produces its named error and obeys the same side-effect/lifetime constraints as other asynchronous operations. Repeated events use separate `next` operations over an owned stream; the core does not introduce an unspecified sequence-sender protocol.

## 33. Telemetry and adaptive control

### 33.1 Authoritative state versus observation

Correctness accounts are exact runtime state: retained/reserved capacity, permit ownership, token balances, request identities and operation obligations. Lossy telemetry never updates those accounts by inference.

Trace events contain monotonic timestamp, flow/node/request identity, owner generation, transition, reason, class, declared charge and relevant queue depth. Each producer writes to a bounded local trace buffer. Dropped records increment an explicit loss counter. Protected paths do not synchronously format or write logs.

### 33.2 Required measurements

The runtime distinguishes offered-arrival time, acceptance, dependency readiness, admission eligibility, dispatch, execution start, execution end, native commit, native result, memory release and receiver delivery.

Latency reports include rejected offers, expired work and unfinished-work age. Measuring only completed admitted tasks can hide overload and coordinated omission. CPU queue delay, token delay, dependency delay, device service, callback retirement and downstream delivery are reported separately where observable.

Memory measurements distinguish page faults, reclaim/compaction indicators, cache events, memory traffic estimates, retained capacity and actual mapped/resident state. PMU multiplex scaling is recorded; it does not reconstruct missing short bursts or provide a portable per-task DRAM counter. [S19, S20]

### 33.3 Controller contract

The controller starts in observation or validated fixed mode. Adaptive mode changes a bounded parameter family at a time, with minimum legal values, hysteresis, dwell time and rollback to a known safe configuration.

Candidate actions include reducing background admission, reducing speculative prefetch, reducing memory-heavy sibling pairing, lowering I/O production depth, or selecting smaller legal tiles. The order and evidence are explicit policy configuration, not assumed universal hardware truth.

Self-induced queue delay alone does not justify further throttling. The controller checks whether pressure, service time or deadline outcomes improved, and whether the change merely moved latency into an unreported queue. It preserves fitting minimum work units and starvation protection.

### 33.4 Tail estimates and acceptance

A few frames cannot support an extreme-percentile claim. As a sampling heuristic, about 100 expected observations beyond percentile `p` requires approximately `100 / (1 - p)` samples: roughly one million for p99.99 and ten million for p99.999. Correlation and nonstationarity reduce the strength of such inference.

Fast control windows use sample counts, deadline miss rate, queue age and robust lower-order statistics. Long validation runs estimate extreme tails with uncertainty and reproducible load. Zero observed failures is not proof of zero failure probability; under an independent-trial model, the usual approximate 95% upper bound is about `3/N`.

The specification sets no fabricated universal nanosecond target or guaranteed percentage improvement. Each release declares a supported workload/hardware envelope and evaluates tail latency, throughput, CPU cost, retained memory and progress together.

## 34. Build, configuration, portability, and ABI

### 34.1 Build products

The project exports a CMake package named `sched-flow` with these target boundaries:

| Target | Contents | Dependency direction |
|---|---|---|
| `sched_flow::core` | Header/template protocol and core algorithms | C++23 standard library |
| `sched_flow::extensions` | Selected scope/cleanup/time and optional generic modules | Core; hosted support where required |
| `sched_flow::memory` | Arena/account/lease implementation | Core support |
| `sched_flow::cpu` | TS/VES backend and kernel registry | Core, memory, native threads |
| `sched_flow::io` | Portable provider interfaces/results | Core, memory |
| `sched_flow::linux_uring` | Linux ring implementation | I/O, native threads, pinned compatible liburing |
| `sched_flow::runtime` | Integrated coordination and configuration | CPU, selected I/O provider, extensions |
| `sched_flow::transport` | Optional transport-services binding | NET/I/O and selected security/resolver providers |

Consumers use `find_package(sched-flow CONFIG REQUIRED)` and link the required `sched_flow::` targets.

Portable core builds without Linux or x86 headers. The integrated Linux/x86-64 build requires its declared CPU/provider capabilities. Header units or C++ modules are optional packaging; the required interface remains ordinary headers.

Kernel variants are separate translation units/objects with explicit target flags. The default library compilation target must not require AVX2 merely because VES is enabled. Exported configuration prevents mismatched inline/template ABI assumptions.

### 34.2 Feature manifest

Every build exports a machine-readable and programmatically queryable manifest containing:

- Library semantic version, profile revision and correction IDs.
- Compiler, standard library, target ABI, exception/RTTI mode and optimization settings.
- Enabled public modules and optional provider features.
- Core compatibility adapter/decomposition schema versions.
- Kernel manifest schema and cost-model versions.
- Linux/liburing interface baseline and tested exact versions.
- ISA/OS-state requirements, configured topology policy and numeric model.
- Allocator/reclamation policies and debug/integrity behavior.

The build checks required C++23/library features rather than assuming them from a compiler brand alone. At least one supported GCC and one supported Clang toolchain must be validated for the required profile. Compiler plugins are separately pinned to compatible Clang/LLVM interfaces.

### 34.3 Runtime configuration

Configuration is immutable where it controls object layout, pool sizing, ring features or ownership. Mutable policy fields use versioned validated updates.

| Group | Required fields |
|---|---|
| Topology | Allowed CPUs, worker count/policy, owner placement, SMT compatibility policy |
| Storage | Retention cap, allocated cap, arena profiles, metadata counts, reclamation domain |
| CPU admission | Root/class rates and bursts, active permits, legal segment bounds, fairness limits |
| Flow frontier | Maximum nodes/edges, expansion capacity, handoff/result/cleanup reservations |
| I/O | Shards, SQ/CQ capacity, logical/native/control records, shared device groups |
| Streams | Connections, offered bytes/buffers, fragments, pending consumer/delivery capacity |
| Retirement | Callback records/service capacity, management-worker limits, timer capacity |
| Observation | Trace capacity, loss handling, metric collection and controller mode |
| Integrity | Contract-violation action, fatal provider action, diagnostic sink |

Validation rejects overflow, impossible fitting work, inconsistent class hierarchies, unsupported flag combinations, insufficient control capacity and contradictory ownership policies. Error messages identify the field and violated invariant without requiring the user to decode an unrelated native failure.

Defaults are conservative correctness choices. Hardware-dependent rates, active depths and vector pairing require a declared profile or calibration; the library does not pretend one fixed value fits all machines.

### 34.4 Exceptions and allocation

The required hosted profile supports C++ exceptions for construction/connect failures and algorithm-defined asynchronous exception capture. `start` and receiver completion obey their nonthrowing contracts.

An optional no-exceptions/static profile lists its supported facilities and callable constraints. It does not silently terminate for operations whose required contract needs recoverable error delivery, or allocate from a hidden heap when supplied storage is exhausted.

All allocator-aware facilities document allocator query timing, ownership, propagation and allocation failure. User payload allocation remains distinct from runtime metadata allocation. Protected-path allocation instrumentation is part of validation.

### 34.5 Source and binary compatibility

Template sender/receiver types are source-level interfaces tied to the manifest. No stable cross-compiler C++ ABI is promised for arbitrary template instantiations.

Non-template runtime controls use versioned implementation boundaries. Plugins and external providers exchange a versioned manifest/registration ABI, not private C++ object layouts. Cross-DSO ownership identifies the allocator/deallocator owner and ensures code remains loaded until every callback/kernel/control can no longer invoke it.

Optional interoperability wrappers translate protocol, environment, stop and completion semantics explicitly. Merely aliasing namespaces is not an adapter between independent CPO type identities.

## 35. Invariants and acceptance requirements

### 35.1 Required invariants

| ID | Invariant |
|---|---|
| INV-01 | Every started operation produces at most one terminal receiver call and remains owned through its allowed lifetime |
| INV-02 | Completion never leaves an accessor that can touch a destroyed public operation state |
| INV-03 | Publication, closure and finalizer arbitration cannot lose the final progress event |
| INV-04 | Scope join waits for protected child destruction and receiver callback tails |
| INV-05 | Root unique retention plus valid future promises never exceeds the active configured bound |
| INV-06 | One allocation generation is charged once at the root across CPU/I/O lease transfers |
| INV-07 | Active execution permits do not cross asynchronous dependency/resource waits |
| INV-08 | CPU software charges obey the root/class conservation rules; postcommit cancellation does not refund them |
| INV-09 | Distributed grants cannot duplicate credit, outlive acknowledged recall, or retroactively mint refill |
| INV-10 | Every legal deferred request has a reachable progress event and an aging/service policy |
| INV-11 | No protected segment executes an unsupported ISA or accesses beyond its authorized span |
| INV-12 | Each non-temporal-store issuer completes its own required fence before publication |
| INV-13 | Control progress does not require ordinary application queue space or traffic tokens |
| INV-14 | Every native request follows its request-family retirement grammar |
| INV-15 | Cancellation CQEs never substitute for target/memory-release completion |
| INV-16 | Native identity and provided-buffer ID reuse occur only after old events cannot alias new ownership |
| INV-17 | Postcommit I/O failures preserve progress and effect uncertainty |
| INV-18 | Result-delivery failure never silently implies rollback or safe retry |
| INV-19 | Closing roots preserves accepted bounded descendant and cleanup rights |
| INV-20 | Online-return closure cannot race a late access to a destroyed owner/notifier |
| INV-21 | External result values may survive joined execution only through independent storage ownership |
| INV-22 | Telemetry loss cannot corrupt authoritative accounting or fabricate evidence |
| INV-23 | Optional feature enablement cannot weaken baseline ownership or error semantics |
| INV-24 | Shutdown timeout preserves unfinished owners; it does not free live storage to force completion |

### 35.2 Protocol and generic-module verification

| Test group | Required cases |
|---|---|
| Compile-time protocol | Sender cv/ref environments; typed errors; marker spellings; final-receiver modeling; member customization; unsupported decomposition; no coroutine fallback |
| Correction register | Each ERR-C01–ERR-C07 case, including child-based optional normalization and normalized variant wait |
| Inline completion | Destroy the public state during every value/error/stopped path; verify no post-call access or hidden move requirement |
| Dependent/fan-in | Inline children, connection/capture exceptions, sibling stop, error-only input, start guard and child-order values |
| Shared result | Concurrent subscribers, shared source environment, one source start, subscriber stop semantics and cache lifetime |
| Scope | Close/nest/join races, unstarted associations, non-consuming connections, callback-tail lifetime and join delivery failure after quiescence |
| Cleanup | Primary/use/capture failure, guaranteed release, empty-success constraints, release error and destruction-before-release |
| Queue | Push/pop/direct-handoff races, closed draining, move failure, committed delivery failure, managed waiter bounds and cross-queue ordering |
| Time/race | Manual-clock boundaries, overflow, inline timer winner, start authorization, loser drain and bounded-stack repetition |
| Optional try/erasure | Signal-safe profile constraints; terminal retry semantics; erased query contract, alignment and active-state stability |

### 35.3 CPU and memory verification

| Test group | Required cases |
|---|---|
| Root memory | Concurrent promises at the cap; allocation rounding; shared slices; cross-domain copies; rejected cap reduction |
| Admission | All-or-none root/class/permit debit; stop-before/after commit; no ordinary queue hop after execution commit |
| Token arithmetic | Saturation, zero rates, fractional refill, wrap/overflow, long idle periods and old-rate reconfiguration |
| Grant accounting | Duplicate/out-of-order reports, unreported spending, unused return, recall, shrink below outstanding grants and paired classes |
| Progress | Last-worker parking, gate-contention wake, refill-only wake, bounded scan, large-request accumulation and idle-grant recall |
| Operation close | Publisher racing seal, administrative settlement after seal, cleanup/ref-count finalizer races and reentrant completion |
| ISA/SMT | Unsupported variant rejection, stable migration-domain validation, sibling permit contention and explicit numerical mode |
| Memory pipelines | Yielded pointer lifetime, epoch retention, minimum legal steps, prefetch address safety and no unadmitted speculative charge |
| Stores/slices | Per-worker non-temporal fence; disjoint output; exact incremental receive-slice bounds |
| Preparation | Partial population failure, lock-limit failure, huge-page policy/observation mismatch and no hot-path mapping maintenance |

### 35.4 Native I/O verification

| Test group | Required cases |
|---|---|
| Submission/progress | Partial submit, enter errors, continuous local work with deferred task work, wake-poll rearm and CQ pressure |
| Cancellation | Stop before adoption, before SQE commit, after commit; separate cancel result; late cancel after target result; every zero-copy release |
| Identity | Delayed CQE/control event, generation reuse, provided-buffer ID reuse, malformed IDs and no dangling operation pointer |
| Files | Zero/short transfer, EOF, no-progress write, offset overflow, append conflict, range ordering and exact/all prefix reporting |
| Direct I/O | Reported/unknown alignment, invalid suffix after short transfer, uncertain write effects and registration bounds |
| Durability | Fence before queued write admission, suffixes across fence, sticky write error, shared waiter stop and external-alias limits |
| TCP/UDP | Direction-lane saturation, half-close ordering, failed-connect state, zero datagram, truncation and local-send semantics |
| Streams | Pending-consumer stop, queued-data-before-error, final positive CQE, ENOBUFS pause and no overlapping rearm |
| Buffers | Positive offered capacity, F_BUFFER on all result classes, incremental request/buffer flag combinations and fragment exhaustion |
| Optional accept/bundles | Finite direct-slot generations, unstable peer-address outputs, wrap/partial bundle decode and no suffix replay |
| Zero-copy | F_NOTIF-first decode, error plus F_MORE, notification values, independent send-order/reuse barriers and bounded suffix records |
| Close | Concurrent/late closes, full application mailbox, control reservation, already-closed inline completion and failed cleanup ownership |

### 35.5 Cross-domain and shutdown verification

Required scenarios include:

1. Seal roots between each stage of CPU → I/O → VES → I/O cleanup. New roots fail while accepted obligations finish or safely cancel.
2. Fill application queues and exhaust CPU tokens while cancelling I/O. CQ processing, callback retirement, permit return and cleanup continue without overflow allocation.
3. Complete effectful I/O, then force CPU delivery failure. Ordinary composition follows its documented semantics; preserving delivery retains the complete source outcome.
4. Hold returned leases beyond execution join. Race the final return against online/offline gate transition. No dead notifier access or forbidden worker-side unmap occurs.
5. Admit large legal I/O requests under continuous small requests. Capacity-release turns provide a service opportunity without partial permit hold.
6. Race close/finalization with a generic callback paused on another thread. Reserved retirement preserves reactor progress and final completion waits safely.
7. Reject self-dependent scope/runtime joins. External coordination drains both resources without closing a needed downstream resource early.
8. Hold a native release or application callback indefinitely. Shutdown remains incomplete and preserves owners; timeout diagnostics do not claim quiescence.
9. Unload a plugin/provider only after every code reference, manifest instance and callback retires. Attempted early unload is rejected.
10. Disable optional features and privileged telemetry. Mandatory correctness remains intact and capability reports remain truthful.

### 35.6 Evidence required for release

Verification combines deterministic mock schedulers/clocks, model checking or exhaustive small-state interleavings for critical protocols, compiler signature tests, fault injection, sanitizers, and real native tests on declared kernel/toolchain profiles.

Native tests complement simulation; a mock CQ cannot establish real kernel buffer-release behavior. Sanitizers complement ownership proofs; they do not prove every kernel/DMA access lifetime. Each optional feature has its own enablement evidence.

Performance evaluation includes sequential scans, random/pointer-chasing access, mixed TS/VES load, saturated SMT pairs, read/write pipelines, persistent receives, cancellation storms, memory pressure and shutdown under load. It compares with a simpler fixed-policy baseline and reports offered load, rejection, unfinished age and throughput as well as latency distributions.

This specification does not report those tests as passed. A conforming implementation publishes results, supported profiles, known exclusions and reproducible configuration with its release.

## 36. Worked contract examples

### 36.1 Shared input and promised output

A read produces one 128 KiB reusable input unit. Its CPU consumer has a 64 KiB output-unit promise. Initially `U = 128 KiB` and `R = 64 KiB`, for 192 KiB total retention responsibility.

Moving the input lease from I/O to TS and then VES leaves `U` unchanged. Materializing output changes the accounts to `U = 192 KiB`, `R = 0`. The read's CQE releases its active device permit but does not release the input's retained charge. The final input lease return releases 128 KiB once that unit is reusable.

The example assumes those are actual reusable-unit capacities. If alignment or allocator rounding selects larger units, the promise reserves the larger capacity before acceptance.

### 36.2 Effectful completion followed by scheduling failure

A write confirms 4096 bytes. Its ordinary `continues_on(ts)` handoff fails because the target cannot accept delivery. The visible composite error does not mean the write had no effect.

With `deliver_on_preserving`, the error owns a source packet containing the successful 4096-byte transfer result and a separate delivery cause. Recovery can distinguish “write completed; processing did not run” from “write did not commit.” Buffer and resource lifetime do not depend on running the rejected continuation.

### 36.3 Incremental receive and vector access

A 16 KiB receive unit has produced a completed 1500-byte slice while the kernel retains the remainder. The VES consumer can read exactly that slice under its lease. It cannot issue an unmasked vector load across byte 1500 merely because the allocation continues.

The publication retains the whole reuse unit until native buffer ownership and all slice leases end. A new consumer slice adds a reference and fragment record, not another 16 KiB root allocation charge.

### 36.4 Shutdown with accepted descendants

An accepted TS stage has reserved a read result and a VES handoff. Root shutdown begins before the read is submitted. Drain mode keeps the read and VES resources available through the accepted descendant capability.

The read completes, VES processes the input, and registered cleanup closes the file. The generic scope rejects any new association after its own close, but existing child states remain protected by the accepted parent. Only after those obligations and callback tails end do the resource gates retire.

An output lease returned to the caller may remain after runtime join. Its final release uses the independent reclamation domain. It does not signal the former I/O owner or require a CPU worker to remain alive.

## Appendix A. Corrections and fixed integration decisions

### A.1 Execution correction register

These are project resolutions applied to the selected historical source. They are not represented as an official ISO errata publication.

| ID | Selected correction |
|---|---|
| ERR-C01 | Expose `read_env`; omit the stale core synopsis spelling `read` |
| ERR-C02 | Expose `stop_callback_for_t`; keep alternate callback-alias spellings private |
| ERR-C03 | Run-loop execution queries the stop token through `get_env(receiver)` |
| ERR-C04 | Preserve finish-before-run and drain accepted work before loop return |
| ERR-C05 | Calculate `split` storage/signatures using its actual shared predecessor environment |
| ERR-C06 | Constrain variant wait using the normalized sender it actually consumes |
| ERR-C07 | Calculate `stopped_as_optional` admissibility/value type from the forwarded child and actual environment, avoiding self-recursive outer-adaptor computation |

ERR-C07 is also corroborated by the later child-based wording in P3557R1. Only that narrow operand correction is selected; later constexpr-diagnostic and completion-domain changes are not imported. [S03]

R10-NC23's coroutine exclusions, decomposition restriction and §1.2 completion-payload forwarding rule are compatibility boundaries, not claims that those source requirements never existed. Verify forwarding with direct-member versus CPO prvalues for both value and error, accepted reference payloads, and an immovable `connect` result.

Amendment A2 adds the typed inline-sender discovery boundary in §4.1. Test the typed alias, `sender_in`, standalone CPO and receiver connection for immovable `E` and borrowed `E&&`, with both by-value and reference-taking queries.

### A.2 Cross-specification decisions

| ID | Resolved issue | Required decision |
|---|---|---|
| INT-01 | Three possible execution vocabularies | One CPO/type identity and one selected compatibility profile |
| INT-02 | “Exactly two schedulers” versus I/O and reference schedulers | Exactly TS/VES computational roles in one fabric; other resources retain their own placement meaning |
| INT-03 | Coroutine bridge in the general draft | Excluded from this implementation profile under the project scope |
| INT-04 | Separate memory budgets | One unique-retention/future-reservation account plus independent activity/registration accounts |
| INT-05 | Scope close versus accepted descendants | New associations remain forbidden; existing associations/frontier rights can own accepted children |
| INT-06 | Worker join versus retained buffers | Separate execution quiescence, thread joining and arena reclamation |
| INT-07 | I/O result names and effects | One canonical `io_error`/transfer/owning-result family |
| INT-08 | Postcommit I/O stop ambiguity | Incomplete committed I/O reports an effect-bearing error, not stopped |
| INT-09 | Ordinary I/O completion versus management | Basic values complete on owner; close/quiescence management has no blanket scheduler claim |
| INT-10 | Close waiting under full queues | Pre-reserved resource cleanup and pre-start waiter quota; unstoppable shared close transition |
| INT-11 | Stop deregistration can block owner | Certified adapters or separately reserved retirement service |
| INT-12 | Delivery failure can hide I/O effects | Preserve core transitions and add explicitly outcome-preserving delivery |
| INT-13 | Large-request starvation | CPU accumulation turns and I/O capacity-release turns |
| INT-14 | Logical CPUs treated as independent AVX units | Physical-core/sibling policy with validated pairing and ISA domain |
| INT-15 | Incremental buffer range safety | Per-publication native identity and exact completed-slice access |
| INT-16 | Zero-copy result conflated with reuse | Separate transfer-order and memory-retirement barriers |
| INT-17 | Native flags treated as optimizations only | Every enabled feature has its own decoder, ownership and version profile |
| INT-18 | Automatic compiler graph claims | Explicit semantic annotations and runtime bindings; conservative unknown effects |
| INT-19 | Independent CPU then I/O shutdown | One root seal and concurrent drain across both resources |
| INT-20 | First-terminal connection selection | Transport establishment uses first eligible fully handshaken success |
| INT-21 | Public queue ordering applied to internals | Strong public ordering remains local to the public queue contract |
| INT-22 | Nonblocking initiation treated as signal-safe | TRY-SCHEDULE requires complete separately certified signal safety |
| INT-23 | Finalizer depends on a lost last event | One serialized finalizer predicate evaluated on cleanup and reference retirement |
| INT-24 | Performance models presented as hardware bounds | Software charges, observations and physical effects remain distinct |

## Appendix B. Input provenance and coverage

### B.1 Reviewed inputs

| Input | SHA-256 |
|---|---|
| `p2300_general_purpose_specification.md` | `d73923129e73315cc7ccfa8d1d85652fe904bb273e11740f4f4fa461eff0e75a` |
| `p2300_io_scheduler_specification.md` | `9a93be5ebda58c88dbb5e459bb112bb20ff8b3f969e7bc6baaea55582ec60fa5` |
| `p2300_ts_ves_memory_tail_latency_specification(1).md` | `634006e110b4e83f567d39f9b94ad856cf093963d918a3fe9b0b264da886e9e7` |

The consolidated document is a new revision authority. The inputs remain provenance; their conflicting rules do not remain parallel normative alternatives.

### B.2 Coverage map

| Input area | Consolidated location | Disposition |
|---|---|---|
| General profiles, protocol, signatures, environments/domains | §§1–5, 34; Appendix A | Retained with explicit R10-NC23 boundaries |
| General operation lifetime and stop | §§6–7 | Retained and strengthened for runtime callback/retirement ownership |
| General reference execution resources | §12 | Retained; hosted computation shares the CPU backend design |
| General policy bulk | §12.2 | Optional independent extension |
| General scopes and spawning | §8 | Retained with join-delivery and callback-tail resolutions |
| General environment and cleanup | §9 | Retained; proposal and strong cleanup remain distinct |
| General public queues | §10 | Optional public module; managed retention added |
| General nonblocking scheduling | §12.4 | Optional complete signal-safe capability |
| General timers/races/repetition | §11 | Retained with precise start/winner arbitration |
| General coroutine bridge | §1.2 | Explicitly excluded from required and optional implementation work here |
| General type erasure | §12.3 | Optional explicit boundary |
| General I/O and networking | §§22, 25–29 | Unified with concrete Linux provider and canonical effect types |
| General transport services | §32 | Optional project binding with first-success establishment |
| General build/diagnostics/verification | §§33–35 | Retained and expanded for integrated library products |
| CPU two-scheduler architecture | §§2, 14–15 | Retained as two roles in one computational fabric |
| CPU ownership, closure, lifetime | §§6–9, 14, 31 | Strengthened to cover native and cross-domain obligations |
| CPU memory accounts and preparation | §§13, 20 | Unified root reservations and independent reclamation |
| CPU traffic charge, commit, tokens | §§16–17 | Retained; accounting made distinct from physical traffic |
| CPU grants, fairness, parking | §17 | Retained with explicit settlement and wake conditions |
| CPU SMT/Linux policy | §18 | Retained without NUMA, EEVDF integration or sched_ext |
| CPU vector tiles, AMAC, prefetch/stores | §19 | Retained without coroutine support |
| CPU compiler assistance | §21 | Retained with evidence/semantic separation |
| CPU controller and tail analysis | §33 | Retained with offered-load and uncertainty requirements |
| I/O provider setup, ownership, mailbox/wakeup | §§22–23 | Retained with exact baseline and callback-retirement integration |
| I/O admission, CQ/SQ, native retirement | §24 | Retained; large-request fairness added |
| I/O files, direct I/O, durability | §25 | Retained with full fence/error lifetime |
| I/O network lanes and streams | §§26–27 | Retained with mandatory one-shot bounded backing |
| I/O advanced features | §28 | Optional, isolated capability profiles |
| I/O cancellation, close, fatal handling | §29 | Retained with conservative postcommit semantics |
| I/O shutdown and surviving leases | §31 | Integrated with CPU flow drain and offline arenas |
| Cross-domain delivery and accounting gaps | §§13–14, 30–31 | New normative integration contracts |

## Appendix C. Descriptive source register

The supplied specifications provide the main material being consolidated. The following primary sources identify the selected semantics and the factual checks behind important corrections. Source descriptions explain their relevance without requiring external links. A source's existence is not evidence that the specified implementation already passes its requirements.

### S01 — P2300R10, “std::execution,” 2024 revision

Defines the selected sender/receiver vocabulary, completion signatures, environments, member customization, domains, scheduling and core algorithms. It also contains coroutine bridges and structural-decomposition assumptions that this document explicitly excludes or restricts in R10-NC23. The seven project corrections resolve selected inconsistent spellings or computations without silently importing a later standard draft.

### S02 — Execution design and research papers

P2999R3 explains domain-based customization. P3303R1 addresses lazy customization/signature alignment and is already incorporated through the selected R10 baseline. P2855R1 explains member customization. P3175R0 informs execution-context transitions. P3109R0 identifies broader design gaps; it is research context, not an additional implemented API. Implementation experience from sender/receiver libraries informs design tradeoffs but does not override the selected protocol.

### S03 — P3557R1, “High-Quality Sender Diagnostics with Constexpr Exceptions”

Its later `stopped_as_optional` wording derives the normalized value from the child sender and forwarded environment. This corroborates the narrow ERR-C07 correction. Its broader diagnostic, constexpr and domain changes belong to a different baseline and are not adopted here.

### S04 — C++ stop-token callback synchronization wording

The stop-token concepts specify registration, immediate invocation and synchronization with callback destruction. Deregistration can wait for an invocation on another execution agent. This supports the separation between generic callback compatibility and a protected runtime's bounded retirement requirements. A short callback body alone does not establish a bounded destructor.

### S05 — P3149R3, asynchronous scopes

Provides the scope/token concepts, concrete counting scopes, nesting, joining and spawning design. It emphasizes association ownership and quiescence beyond merely observing a result. The project makes join delivery errors, closure, result-cache lifetime and callback-tail protection explicit. Those resolutions are identified as a derived project profile.

### S06 — P3284R0, environment modification and cleanup

Provides the design basis for environment overrides, stop masking and cleanup composition. Its capture-before-cleanup behavior motivates keeping `finally` distinct from the stronger project `finally_always` and owned-resource contract. The document does not mislabel capture-failure cleanup as an automatic guarantee of the original adaptor.

### S07 — P0260R19, bounded concurrent queues

Provides queue capacity, status, asynchronous waiter and ordering requirements. The project resolves interface inconsistencies explicitly and preserves the selected cross-queue sequential ordering contract. Queue element capacity does not alone bound producer captures or waiter metadata; managed-runtime accounting adds that separate limit.

### S08 — P3481R1, policy-bearing bulk execution

Provides policy/chunked bulk design and invocation permissions. It is an optional extension, separate from R10 core bulk. Permitted parallelism does not establish a fixed worker count or automatically validate a vector kernel's access, numerical or memory-charge contract.

### S09 — P3669R3, nonblocking scheduling

Provides the selected try-scheduler vocabulary and terminal would-block result. Its signal-safe initiation requirement is stronger than an ordinary nonblocking queue attempt. The project advertises this profile only for providers and receiver environments that satisfy the complete requirement.

### S10 — “Asynchronous Memory Access Chaining,” original AMAC research

Explains interleaving independent memory-dependent computations using explicit per-item state to increase useful overlap of cache misses. The transferable technique is bounded state progression and independent work, not a notification that a prefetched cache line is ready. Hardware/workload measurements determine whether added state and prefetching help.

### S11 — CoroBase research and source project

Demonstrates memory-stall overlap, batching, prefetching and scheduling choices in a data-processing system. The scheduler design adopts those memory-pipeline principles through ordinary state machines. It does not import the coroutine execution mechanism, database transaction semantics, or reported database performance as a game-engine guarantee.

### S12 — Networking and C++ transport proposals

N4734 supplies historical networking resource/buffer concepts, not the execution protocol used here. P2762R2 discusses sender-based networking and resource/scheduler association. P3185R0 and P3482R0/R1 explore transport-independent direction, properties and portable endpoint representations. These proposals inform the project API but do not jointly define a complete standardized C++ transport binding.

### S13 — RFC 9621, RFC 9622 and RFC 9623

Describe transport-services architecture, the abstract transport API, and implementation guidance. They inform preconnection properties, candidate selection, message/connection distinctions and secure operation. The optional C++ binding supplies its own concrete ownership, boundedness and result contracts.

### S14 — Processor architecture and optimization manuals

Intel architecture/optimization documentation and applicable processor-vendor guidance describe ISA discovery, OS state requirements, SMT resource sharing, cache/prefetch behavior and store ordering. The specification derives conservative capability and publication rules from these sources. Processor-specific frequency or performance observations require a matching measured profile rather than a universal constant.

### S15 — Linux scheduling and affinity interfaces

Linux scheduling, affinity, nice and utilization-clamp documentation distinguishes runnable-thread policy, allowed CPUs, priorities and utilization hints. These controls influence placement/service but do not reserve a physical core or guarantee application deadlines. The library remains a normal userspace runtime under the native scheduler.

### S16 — LLVM non-temporal-store fence handling

LLVM's x86 fence handling and processor store-order requirements identify the need to order non-temporal stores before externally visible completion. This supports a per-issuing-worker fence protocol, alongside C++ publication synchronization. It does not establish persistent-storage durability.

### S17 — Linux memory population, locking and direct-I/O interfaces

The memory-advice and locking manuals describe population behavior, possible partial failure, locking limits and mapping effects. They support treating preparation as explicit setup state and separating residency from device registration/pinning. File/direct-I/O requirements are further described under S24.

### S18 — Linux transparent huge-page documentation

Explains huge-page policy, actual backing, collapse/compaction and related behavior. A policy request is not proof of effective backing or absence of future stalls. The implementation therefore reports observed status and keeps expensive preparation out of admitted hot paths.

### S19 — Linux pressure-stall and memory-control documentation

PSI and memory-control interfaces expose pressure and resource constraints. They help distinguish stalled execution, reclaim pressure and configured limits. They do not directly measure every RAM access or establish a portable DRAM-bandwidth budget.

### S20 — Linux performance-event interfaces

Performance-event documentation describes event availability, permissions, multiplexing and counter interpretation. It supports explicit unknown/unavailable states and recorded scaling. Counter samples complement authoritative runtime ledgers; they cannot reconstruct every short burst or prove per-task physical traffic.

### S21 — Clang plugin and attribute documentation

Defines frontend extension mechanisms and parsing/semantic hooks. These support task annotations, validation and manifest emission at explicit boundaries. Plugin interfaces are compiler-version-sensitive and require a pinned compatible build.

### S22 — LLVM alias analysis and MemorySSA documentation

Explains compiler memory-effect analysis and its assumptions. The information is useful for local dependency evidence and cost hints. Unknown callees, dynamic ownership and cross-component mutable state require conservative handling or explicit trusted contracts.

### S23 — liburing deferred-work and progress documentation

The `io_uring_get_events` interface runs outstanding work and flushes completion events, including work deferred by `DEFER_TASKRUN`. This supports explicit kernel-progress calls even when the owner is busy processing userspace work. CQ memory polling alone is not the selected progress protocol.

### S24 — Linux positional I/O, direct I/O and synchronization manuals

Positional transfer, open/direct-I/O, `statx` alignment and file-synchronization documentation defines native limits and effect caveats. The project adds logical exact/all aggregation, file-control range ordering and durability epochs. Unknown alignment or uncertain write effects are not hidden by automatic replay.

### S25 — liburing receive and multishot receive documentation

Defines request continuation flags, selected-buffer behavior and multishot termination. A positive final event still contains data; absence of continuation ends the request. The project adds bounded consumer queues and independent stream/consumer ownership.

### S26 — io_uring maintainer's Linux 6.11/6.12 feature description

Describes incremental provided-buffer support and its selection/completion assumptions. It supports the explicit restriction against forcing the selected incremental profile through `IOSQE_ASYNC`. The implementation also maintains private publication cursors and separates request continuation from buffer continuation.

### S27 — liburing bundle documentation and version-matched implementation

Describes bundled receive/send interfaces and buffer selection. Some shorthand descriptions do not by themselves establish the entire final-event grammar. Therefore bundle enablement requires exact-version evidence, bounded frozen publication batches, and validated byte-to-buffer decoding.

### S28 — liburing and Linux zero-copy send documentation

Distinguishes transfer-result events from memory-release notifications. A continuation indication can require notification even after an error result. This supports waiting for actual payload reuse safety and never counting notification values as transferred bytes.

### S29 — liburing accept and direct-file allocation-range documentation

Defines one-shot/multishot accept, direct-slot allocation ranges and address-output caveats. A range bounds installed slots but does not supply an application cleanup-generation bound. Finite nonrecycling batches and stable peer-metadata ownership are project requirements derived from that distinction.

### S30 — liburing buffer-registration and cloning documentation

Describes registered-buffer sharing and version-specific cloning interfaces. The selected profile uses whole-table cloning into an empty destination and does not import later subset/replacement fields. Registration lifetime remains separate from application read/write ownership.

### S31 — liburing cancellation documentation

Defines cancellation request results and their relationship to target requests. Cancellation success, not-found and already-in-progress results do not replace the target's own retirement protocol. Independent request identities and late-event ownership are therefore mandatory.

### S32 — liburing direct-close documentation and Linux close semantics

Distinguishes ordinary descriptors from ring-local direct indices and the required direct-close preparation. It also informs the prohibition on blindly retrying a reused ordinary descriptor number. Cleanup state records actual ownership resolution, not merely an attempted close.

### S33 — io_uring setup, enter and queue-exit documentation

Defines ring capabilities, submission/progress entry, native event behavior and teardown operations. The project selects a conservative ordinary-ring profile and drains native obligations before normal teardown. Unmapping/closing the ring is not used as a substitute for each operation family's buffer-release evidence.

## Appendix D. Terms and implementation boundaries

| Term | Meaning in this specification |
|---|---|
| Computational fabric | One set of workers and shared CPU admission/placement machinery |
| TS | Interface for logical/support/general CPU tasks |
| VES | Interface and dispatch path for registered vector work on that fabric |
| Owner | Agent with exclusive mutation authority over a native resource or ledger |
| Root | Independently accepted application flow/operation |
| Frontier | Bounded set of resources promised to reach the next safe release point |
| Descendant capability | Authority for accepted bounded continuation/cleanup after root closure |
| Operation state | Stable connected sender/receiver state subject to asynchronous lifetime rules |
| Native request record | Independent identity and retirement state for a kernel operation |
| Callback tail | Protected execution after receiver entry that may outlive operation-state destruction |
| Reuse unit | Allocation block whose whole capacity remains retained while any part prevents reuse |
| Slice | Authorized byte range with a lease on its parent reuse unit |
| Token | Consumable modeled traffic allowance, replenished only by its accounting rule |
| Permit | Concurrent activity allowance returned at the specified exit boundary |
| Grant | Identified temporary distribution of token allowance, not execution permission |
| Commitment | Explicit point after which cancellation cannot undo the specified ownership/effect obligation |
| Retirement | End of all accesses/events that prevent safe identity or storage reuse |
| Execution quiescence | Absence of obligations requiring the runtime's execution resources |
| Arena reclamation | Final release of mappings after independent storage ownership ends |
| Profile | Versioned set of supported contracts, capabilities and restrictions |

All optimizations remain subordinate to these ownership and progress contracts. A conforming implementation can use different internal data structures when it proves the same invariants, exposes the same public behavior, and supplies the required profile-specific evidence.
