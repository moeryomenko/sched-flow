# Performance benchmark audit

Audited revision `2bc7a70bd19fcd71bb6db39c2439f7f47854be6c` on
`main` with a clean index and worktree before this document. The checked-in
GCC and Clang presets use Ninja, Release, and CTest. The format preset adds
native io_uring compile contexts with liburing 2.15. The CMake toolchain
probe requires C++23, standard-library identification, exceptions and RTTI
in the producer. The repository has separate installed-package fixtures
and source-private native development fixtures.

## Inventory and coverage

“Development” denotes runnable code or replay infrastructure. It carries
no release qualification by itself.

| Repository home | Existing workload or evidence | Runtime coverage | Gap |
|---|---|---|---|
| `benchmarks/load.py`, `evaluate.py`, `calibrate.py` | Seeded local FIFO offered-load ledgers, calibration and scoring | Admission and queueing model | Model calibration cannot stand in for native P2300 or scheduler stage costs |
| `benchmarks/cpu-workloads` | Native TS/VES replay, placement probes, saturated refill, SMT permit policies, scalar/branch/vector/chase/stream/mixed and allocator workloads, raw `perf stat` receipts | TS, VES, placement, permits, useful work, scheduler latency and allocation provenance | PERF-003 lifecycle ladder, PERF-004 fully matched isolation/sibling/separate-core interference, PERF-005 cache-aware chain sweeps, PERF-010 runnable-delay joins, PERF-011 independent prefetch comparisons |
| `benchmarks/memory` | Raw allocator adapter, closed/open-loop installed scheduler fixture, fixed/adaptive credit diagnostics, pressure/reuse fixture and local paired comparison | Allocators, future allocation, observed cache debt, repeated extent advice | PERF-006 staged sizes/lifetimes/remote ratios, normalized Jain fairness and per-owner time series. PERF-007 observed pressure and physical reclaim. PERF-008 dedicated remote producer/owner and retirement measurements |
| `benchmarks/pressure-workloads` | Deterministic memory, cancellation and shutdown native workloads with accounting and scope checking | Memory pressure proxies, cancellation, lifecycle under load | Controlled cgroup pressure, RSS/PSS and physical reclaim qualification, cross-subsystem integrated arrivals |
| `benchmarks/io-workloads` | Native FILE and TCP replay with isolated inputs, accounting and adapter identity | File completion, fixed resources, TCP loopback, backpressure paths | PERF-012 dedicated hardware-device profiles and queue/CPU metrics. PERF-013 physical network separation, traffic profiles, buffer/notification lifetime and class fairness |
| `benchmarks/scan`, `scan*.py` | Native scalar/vector sequential scan smoke, deterministic scan ledgers and priming | VES, bandwidth and cache-sensitive scanning | PERF-005 full access matrix, independent-chains, cache-capacity boundaries and IBS attribution |
| `benchmarks/sample-workloads` | Synchronized native blocks, sample design and workload ledgers | Cross-family development experiment geometry and accounting | PERF-014 genuinely composed end-to-end workloads and arrival phases |
| `benchmarks/paired-score` | Plan validation, matched receipts, scoring, whole-arm descriptors | Deterministic pairing, statistical decisions and provenance | PERF-017 shared host lock, capability and profiling bindings, interrupted-run lifecycle, reusable three-mode workflow |
| `benchmarks/cohort-handoff` | Offline custodian matching and synthetic whole-arm dispatch | Cohort separation, plan/ledger custody | No equivalence between a synthetic handoff and operational hardware isolation |
| `benchmarks/release_successor` | Versioned plans/claims, signed custody, evidence readers, family replay, rank/statistical checks and telemetry joins | Cross-family qualification and offline successor scoring | Reuse its identities, validators and scoring. Source presence does not establish a qualified cohort |
| `release-manifest.json`, `release_preflight.py`, `release_artifacts.py` | Frozen release gates and artifact compatibility checks | Release authority | Existing offline manifest has nine workload entries and no live release execution handoff. Preserve these gates |
| Runtime and test suites | Runtime trace/control metrics, CPU admission/fabric tests, memory and native consumer tests | Stage, cancellation, permit, allocator and lifetime correctness | PERF-009 independent queue/publication/pool/wakeup microbenchmarks. PERF-015 pinned equivalent external adapters beyond existing seams. PERF-016 compiler comparisons with separate training/evaluation |

The tracked benchmark inventory was enumerated across every directory.
The complete path list is retained locally under
`.agent/tasks/sched-flow-9kt/benchmark-files.txt`.

## Phase A gaps and reuse

- **PERF-002.** Existing CPU placement reads effective affinity and sysfs
  sibling topology. The local memory comparison records affinity, sibling
  strings, governors, THP, RAM, thermal readings and build hashes. Reuse
  these conventions. Add one reusable schema for effective cgroup mounts
  and ancestor constraints, sparse CPU sets, cache-sharing domains,
  clock sources, ISA and kernel capabilities, and separately observed
  PMU advertisement versus access. Keep affinity scope visible.
- **PERF-001.** `src/runtime/metrics/hardware.cpp` uses native
  `perf_event_open` and records enabled/running durations for cycles,
  cache and LLC metrics. Runtime traces and allocator counters remain
  existing sources. The saturated capture adapter wraps `perf stat`
  with a raw CSV sidecar. Unify benchmark collection and adapter
  status handling. Missing capabilities include general event discovery,
  permission reasons, comparable normalization and overhead evidence,
  `perf record`, IBS, scheduler traces, optional eBPF artifact intake,
  and reusable process/cgroup/PSI snapshots. Existing successor SMT
  scheduler-event evidence readers can consume eligible raw traces.
- **PERF-017.** Reuse adapter identity, workload ledgers, paired scorer,
  successor receipts and custody interfaces. Bind capabilities and
  telemetry through a versioned research extension or sidecar. Assign
  explicit mode and qualification status. A diagnostic capture does
  not enter the release scorer by default. Keep calibration and
  evaluation membership disjoint and thresholds frozen before results.
  Use an OS-locked, host-shared lease outside per-worktree paths. Record
  same-host namespace and lock visibility before claiming isolation.

## Audit checks

- Local Linux `7.3.7-arch1-1` x86-64, Clang 23.1.5, Ryzen 7 7800X3D,
  eight reported physical cores, 16 online logical CPUs, and 96 MiB L3.
  These were observations, not planned fixture parameters.
- `perf stat -e cycles,instructions -- true` succeeded. The host exposes
  `ibs_fetch` and `ibs_op` under sysfs. Sampling permissions and usable
  IBS/tracepoint/eBPF encoding support remain unverified. No benchmark was
  qualified by this smoke probe.
- `python3 -B -m unittest discover -s benchmarks -p test_release_preflight.py`
  passed 9 tests. The same command with `test_paired_score.py` passed 28.
  These are audit baselines, not Phase A acceptance or performance evidence.
