# Phase A implementation proposal

The work is tracked in Beads under `sched-flow-9kt`. The inventory and
coverage matrix are in [the benchmark audit](benchmark-inventory.md).
The entry path is PERF-000 → PERF-002 → PERF-001 → PERF-017. Later
work consumes the capabilities shown in the Beads dependency graph.
Phase B begins after Phase A local qualification review. Existing
release-specific Beads and frozen release gates retain their own lifecycle.

## PERF-002 · Capability manifest · sched-flow-9kt.2

1. Build a reusable benchmark-side reader and versioned manifest. Derive
   the effective CPU set from process affinity, online CPUs and effective
   cpuset where available. Resolve the cgroup v2 mount root and membership
   from mountinfo and cgroup data. Record ancestor limits, per-CPU
   package/core and sibling sets, cache-sharing groups, ISA usability,
   kernel and native io_uring probe status, clocks, PMUs/IBS, governors,
   thermals and available memory. Preserve query scope and raw provenance.
2. Use synthetic proc/sys fixtures for restricted and sparse CPU masks,
   nested mount roots, quota inheritance, absent and denied files, and
   malformed data. Smoke the actual host and record discovered capabilities
   separately from permissions and successful measurements.

## PERF-001 · Profiling adapter · sched-flow-9kt.3

1. Add a benchmark-only optional native collector against Linux UAPI.
   Reuse current runtime counter semantics and keep the installed runtime
   API unchanged. Define collection scope, child/thread inheritance and
   phase boundaries explicitly. Pin software event units and selectors
   by the UAPI, and discover optional event selectors through the host.
   Preserve raw count, time enabled/running, scaling, multiplexing and
   invalid data. Normalize only by validated positive useful work in the
   corresponding capture scope.
2. Adapt the existing SMT wrapper into shared Python orchestration for
   stat and diagnostic record collection. Support IBS, scheduler events
   and optional eBPF artifact adapters through feature probes and explicit
   unavailable/denied/invalid outcomes. Retain raw stdout or structured
   sidecars with hashes. Add process, cgroup and PSI snapshots and
   distinguish cumulative counters from gauges and pressure deltas.
3. Attach first to an existing CPU workload and installed-package memory
   workload. Validate unavailable events, denied open, zero time running,
   malformed/multiplexed reads, useful-work normalization and disabled
   bypass. Compare matched profiled and unprofiled executions to report
   overhead as its own experiment. Preserve native trace correctness/loss
   checks and keep diagnostics explicitly marked.

## PERF-017 · Research qualification · sched-flow-9kt.4

1. Extend plan/receipt validation with a versioned research evidence
   envelope that carries capability digest, mode, workload-ledger digest,
   exact executable/build identity, counter units/status and raw evidence
   references. Keep old schema readers and frozen release decisions
   unchanged. Define `PASS`, `FAIL`, `INCONCLUSIVE`, `UNSUPPORTED`,
   `INVALID` and `NOT_RUN` at the decision boundary.
2. Run qualification, calibration, configuration freeze, held-out paired
   measurement and offline scoring in that order. Use the existing
   scorer and preserve failed/interrupted artifacts. Require the lock's
   path and inode to be shared across worktrees and participating
   environments. Keep the lock for the entire measured sequence and the
   worker shutdown. A lock establishes coordination among participants,
   while separate environment observations establish measurement eligibility.
3. Freeze primary/secondary metrics and practical margins before candidate
   evidence. Validate missing telemetry, failure, drift, lock contention,
   cancellation and split leakage with deterministic fixtures. Run focused
   adapter and existing release tests, GCC and Clang preset suites where
   applicable, and independently review exact candidate artifacts. Run
   supported local qualification and capture a reproducible baseline.
   Record unavailable hardware or permissions as `NOT_RUN` or
   `UNSUPPORTED` as applicable. Preserve evidence for inconclusive runs.

Implementation should use separate reviewable changes for capability
parsing, counter collection, external adapters, and qualification
orchestration. Runtime optimization proposals begin with collected,
attributable evidence. Phase A does not require adopting a new runtime
policy or changing a release threshold.
