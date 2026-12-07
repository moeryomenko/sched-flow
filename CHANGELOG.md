# Changelog

## Unreleased

- Add opt-in adaptive scheduler cache credit with worker and shared resources,
  pressure handling, and backlog diagnostics.

- Add an opt-in cache budget domain for allocator resource slots.

- Add a scheduler resource allocation origin query.

- Expose the calling thread’s bound worker resource.

- Add opt-in worker resource maintenance for runtime-owned CPU lanes.

- Add opt-in bounded hosted worker resource maintenance.

- Add optional bounded scheduler extent allocations and explicit incremental pressure relief.

- Add an opt-in shared fixed scheduler memory resource with system fallback.

- Add an owner-bound worker memory resource with remote deallocation.

- Add a typed object pool adapter for resource-backed object storage.

- Add opt-in [memory resource bindings](docs/api/memory-execution.md) for
  scheduled senders and scope spawning.

- Add a retained standard allocator adapter for shared resource lifetimes.

- Add reusable aligned vector buffers backed by prepared arenas.

- Add bounded scratch and flow memory resources with explicit lifetime guards.

- Add memory resource, system fallback, and standard and PMR adapters.

- Add [CPU placement policies](docs/api/runtime.md#cpu-placement) for the
  managed Linux runtime. Callers can select one worker per physical core or
  per logical CPU, with one active-work permit shared by each core's siblings.
  Report online eligibility and last-level cache groups, and accept optional
  I/O and callback-retirement CPU pins.

- Export the `cpu` package component as `sched_flow::cpu`, sharing the
  hosted CPU backend. List the supported STATIC profile and its revision
  in the installed feature manifest.

- Arbitrate managed vector stop against CPU admission before charging
  the segment, and report stopped when a committed segment skips its body.
- Preserve the managed vector cancellation reason when CPU retirement
  outruns the I/O owner's shutdown snapshot.
- Preserve the first cancellation reason for managed CPU tasks and their
  successors when the CPU worker sees stop before the I/O owner.

- Add opt-in [fixed CPU admission](docs/api/runtime.md#fixed-cpu-admission)
  to the managed runtime. Existing startup functions still observe modeled
  traffic without limiting it.

- Add [checked scope join preparation](docs/api/scope.md) to reject
  identifiable enclosing-scope dependencies before starting a join.

- Add `runtime::shutdown_status()` so external coordinators can inspect
  outstanding obligations after their deadline and distinguish them from
  published execution quiescence.

- Add a [versioned native CPU task provider ABI](docs/api/provider.md) to
  the managed runtime. An accepted provider task keeps its registration
  alive through completion return, and early application unload is refused.

- Add capability-only Linux io_uring startup for FILE, fixed registration,
  polling, NET, direct accept, segmented bundles, and the managed runtime.
  Use `file_context::start_polling_with_capabilities()` for polling and
  `linux_uring_context::start_with_capabilities()` or
  `start_direct_accept_with_capabilities()` for NET. Existing pinned forms
  retain their signatures and compare both strings against the running kernel.
- Add a [hardware zero-copy receive readiness query](docs/api/hardware-receive.md)
  and a dedicated opt-in TCP receive service to the optional Linux io_uring
  target. Activation requires a live interface and queue plus deployment
  authorization and an independent device-release callback. Ordinary NET
  receive remains the default.
- The installed `features.json` no longer publishes
  `tested_exact_baseline_tuples`, `qualified_polling_profiles`, or
  `tested_polling_fixtures`. `interface_baseline` now identifies the Linux
  io_uring interface. Use `runtime_validation` and the live startup result
  for provider availability; use the [lab inventory](docs/platforms/lab-inventory.md)
  for evidence about a named fixture. `polling_options` and the segmented
  bundle budget keys are the preferred names; the older
  `development_polling_options` and `named_*` budget keys remain aliases.
- Add opt-in direct multishot TCP accept. Finite batches retire their two
  fixed slots before reuse and
  return ordinary socket handles with explicit absence of peer metadata.
  One-shot `accept` remains available with peer metadata.
- Add opt-in whole-table fixed-buffer cloning for Linux FILE.
  The new ring gets local tokens and retains the shared backing
  independently. The paired rings reject overlapping fixed transfers when
  either writes to the shared bytes. Default startup is unchanged.

- Add explicit fixed-file and fixed-buffer registration for the installed
  Linux FILE provider. Registrations use
  ring-local generations, bounded leases, and tagged retirement. Both
  profiles remain disabled by default.

- Add opt-in adaptive prefetch for managed CPU probes, with separate
  queue/service windows that expire across owner gaps, an eligible
  deadline miss rate, bounded dwell and rollback, and reasoned status
  and trace events. `runtime_config`, `runtime_metrics`, and
  `runtime_trace_event` add trailing fields; structured bindings must
  account for the added members.
- Expose managed-runtime offer and latency metrics, live ledger samples
  and bounded per-lane traces with explicit loss counts.
  Ledger readers do not hold scheduling locks. Add bounded per-producer
  submission traces and optional off-path Linux memory and perf samples.
  `runtime_config` adds a trailing sampler field; structured bindings
  must account for the added member.
  Runtime creation rejects a sampler object that overlaps its execution
  backing.
- Add opt-in TCP multishot and incremental receive development probes to
  the installed Linux stream API. One-shot receive remains the default.
- Add opt-in [transport services](docs/api/transport.md) with authenticated
  TLS, bounded DNS and candidate racing, and lease-backed framed messages.
- Add experimental TCP send and receive bundles to the Linux networking
  development probe, with ordered receive slices and retained short-send
  suffixes. Production startup keeps bundles disabled.
- Add opt-in TCP `SEND_ZC` to the Linux networking development probe.
  Borrowed and owning senders complete only after payload retirement.
  `socket_options` has a new trailing preference field; structured bindings
  must account for the added member.
- Dispatch caller-declared FLOW plans through `sched_flow::runtime` with
  per-node CPU, registered vector, control, and native FILE bindings.
- Add `sched_flow::runtime` for a caller-backed managed buffered FILE →
  registered AVX2 affine → FILE pipeline, timed I/O-owner scheduling, and
  coordinated shutdown. Supports caller-driven and explicitly authorized
  runtime-owned agents; result leases can outlive joining and destruction.
- Add [Linux receive and accept streams](docs/api/net.md) with cancellable
  `next` consumers, bounded one-shot prefetch, and retained receive chunks.
- Add the optional `<sched-flow/ext/bulk.hpp>` policy-bearing sender
  adaptors, with a bounded serial fallback and checked caller-backed forms.
- Add core `when_all`, `when_all_with_variant`, `split` and `bulk`.
  Fan-in drains its children before delivery, `split` uses its shared source
  environment for result storage and signatures (ERR-C05), and core `bulk`
  treats a negative signed shape as an empty index range. Checked STATIC
  connections and shared split backing support nonthrowing compositions.

- Add `<sched-flow/ext/cleanup.hpp>` via `sched_flow::extensions`, with
  environment overrides, proposal-style `finally`, guaranteed
  `finally_always`, and owned `with_resource` cleanup. Checked nonthrowing
  forms support caller backing with exceptions disabled.
- Add the relocatable `sched-flow` CMake package with the C++23
  `sched_flow::core` target, version header, and package manifests.
- Add `sched_flow::memory` for bounded, caller-backed root storage reservations
  and reuse-unit leases, including conservative one-hop imports across roots.
- Add checked arena preparation and execution-independent reclamation for
  leases returned after agent shutdown. Linux also supports native arena
  preparation and an explicitly configured maintenance service.
- Add the stop-token vocabulary and allocation-free in-place stop state
  in `<sched-flow/stop_token.hpp>`.
- Add the member-based sender/receiver leaf protocol in
  `<sched-flow/execution.hpp>`, including stable construction of immovable
  operation states, completion tags, and scheduler and signature checks.
- Record R10-NC23 amendment A1 for `set_value` and `set_error`: object
  prvalues are forwarded as xvalues. A receiver can accept an immovable
  payload by reference; immovable `connect` results still use direct
  construction. The feature manifest lists A1 under the partial execution
  module.
- Add `sched_flow::flow` for caller-backed managed DAG validation, storage
  reservations, and bounded descendant rights during root-gate drain.
- Add the optional [Clang recipe analyzer](docs/compiler.md) for checked
  FLOW descriptions and built-in kernel manifests. Ordinary C++ registration
  and flow descriptions remain available without compiler tooling.
- Extend FLOW description schema 2 with opt-in live lease transfers, and
  Clang annotation schema 2 with checked named byte ranges. Existing
  four-field `flow::access` and two-field `flow::binding` aggregate
  initializers still borrow; code that destructures these aggregates by
  arity must account for the added fields.
- Add `inline_scheduler`, `manual_execution_context` and the caller-driven
  `run_loop` in `<sched-flow/hosted.hpp>`, with manual timers, work-limited
  driving and exceptions-disabled forms. The run loop reads stop from the
  receiver environment and preserves finish-before-run (ERR-C03 and ERR-C04).
- Add R10-NC23 sender domain selection, transformation and algorithm
  dispatch; profile-limited sender decomposition; environment queries;
  and completion-signature transforms and type traits.
- Add `sched_flow::io` for portable I/O results, generation-aware
  identities, checked memory lease ranges, and IPv4/IPv6 endpoint values.
  These facilities are usable with exceptions disabled and require no I/O
  provider.
- Add the optional installed `sched_flow::linux_uring` target and
  [FILE senders](docs/api/files.md) for positional and direct transfers,
  owned reads, and close. A caller-driven context adopts regular files.
  Exact/all transfers preserve range ordering and report aggregate progress.
- Add file-local `sync_data` and `sync_all` durability fences to the Linux
  FILE provider. They cover queued writes and keep covered failures sticky.
- Add explicit Linux FILE SQPOLL and io-wq ceiling opt-ins for the A3
  host tuple. Minimum-wait batching and IOPOLL remain available as probes.
  A4 verifies the named IOPOLL probe with an NVMe/ext4 guest fixture.
- Add explicit sender, receiver and scheduler erasure in
  `<sched-flow/ext/erased.hpp>`, with declared receiver queries and stable
  operation storage. Checked caller-backed connections support
  exceptions-disabled consumers. The erased hosted `connect` members
  allocate after the ordinary outer domain transform.
- Add `just`, `just_error`, `just_stopped`, `read_env` (ERR-C01), `then`,
  `upon_error` and `upon_stopped`, with pipeable continuation closures and
  constrained exceptions-disabled forms.
- Record R10-NC23 amendment A2 for inline senders: `sender_in` and
  `completion_signatures_of_t` preserve the receiver environment's exact
  category. The standalone signature CPO forwards rvalues as xvalues.
- Add `sched_flow::hosted` and its bounded `fixed_thread_pool`. Task and
  vector-placement scheduling views use the same worker threads.
- Add opt-in `TRY-SCHEDULE` for the audited Linux x86-64 provider. Its
  caller-owned slot delivers either inline success or terminal `would_block`
  using the fixed atomic-result receiver and `never_stop_token`.
- Add `into_variant`, `stopped_as_optional` and `stopped_as_error` in
  `<sched-flow/execution.hpp>` and the `sched_flow::this_thread` waits in
  `<sched-flow/sync_wait.hpp>`. Variant wait checks the normalized sender
  (ERR-C06); optional normalization checks the forwarded child (ERR-C07).
- Add `let_value`, `let_error`, `let_stopped`, `starts_on`, `continues_on`,
  `schedule_from`, and both forms of `on` for exception-enabled consumers.
- Add checked STATIC preparation for nonthrowing dependent operations and
  execution transitions with explicitly supplied caller backing.
- Add `<sched-flow/cpu.hpp>` to `sched_flow::hosted`: register built-in
  affine and indexed-probe kernels and dispatch finite vector segments on an
  opt-in Linux x86-64 pinned pool. Ordinary vector-view scheduling still
  accepts arbitrary callables; registered kernels require a certified ISA
  and OS execution domain.
- Add FIFO bounded queues in `<sched-flow/ext/queue.hpp>` with asynchronous
  handoff, capped connection and delivery state, and checked caller-backed
  forms. Use the `extensions` package component (`sched_flow::extensions`).
- Add `<sched-flow/ext/scope.hpp>` to `sched_flow::extensions` for counted
  scopes, asynchronous join and eager spawning. Checked caller-backed forms
  support exceptions-disabled consumers and independent future caches.
- Add `<sched-flow/ext/time.hpp>` to `sched_flow::extensions` for monotonic
  manual timers, first-terminal races, timeouts, and bounded-stack repetition.
  Nonthrowing forms support checked caller backing with exceptions disabled.
- Add hosted `sched_flow::ext::deliver_on_preserving` in
  `<sched-flow/ext/handoff.hpp>` via `sched_flow::extensions`. A typed
  delivery error retains the original owned source outcome and scheduling
  cause after operation destruction.
- Add ordinary Linux socket senders and asynchronous handle setup in
  `<sched-flow/linux_uring/net.hpp>` via the optional `linux_uring` component.
  TCP lanes, datagrams, and one-shot accept use the checked io_uring provider.
- Add explicit FILE minimum-wait batching with a separate native issuer.
  The caller continues to adopt control and deliver receivers; native
  cancellation can wait until the data issuer's next turn. `polling_options`
  and `polling_capabilities` add trailing fields.
