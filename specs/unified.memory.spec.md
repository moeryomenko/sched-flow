# sched-flow Memory Subsystem — Implementation Specification

Revision: 2 — unified allocator and capacity control specification.

Status: Proposed; repository compatibility and performance unverified.

Baseline: `e67fe33f65a3940d9a896828306035c92a040771`. This document supersedes both earlier specifications. Preserve the existing build language standard; C++26/P2300 describes the execution model, not authorization to change compiler requirements.
Target: C++26 / P2300, Linux x86-64, TS/VES, Ryzen 7 7800X3D (8 cores, 16 threads), 32 GiB RAM.

## 1. Scope and normative language

SHALL denotes a mandatory requirement; SHOULD denotes a recommendation; MAY denotes an optional feature. Implement a scheduler-integrated allocator, not a process-wide malloc replacement. Use the C++ standard library and Linux interfaces; external allocators are benchmark-only dependencies. No NUMA-specific policy, kernel changes, mandatory affinity, sched_ext dependency, or global operator new interposition.

## 2. Research decisions

| Source | Adopt | Defer or constrain |
|---|---|---|
| mimalloc | Page-local free-list sharding, owner-local heaps, remote free, temporal cadence, abandoned heap adoption | Lock-free algorithms require independent proof |
| TCMalloc | Batch transfer, adaptive cache capacity, hugepage-aware placement | Per-CPU caches and rseq optional; worker ownership first |
| jemalloc | Logical arenas, extent splitting/coalescing, decay, reclamation, profiling | Avoid excessive arena fragmentation |
| sched-flow | Allocation elimination, lifetime-aware resources, TS/VES isolation, SMT-aware maintenance | Adaptive policies require measured evidence |

Prefer inline operation states, intrusive nodes, fixed-capacity structures and reusable buffers before custom allocation. Lifetime hints never authorize reclamation. Core caches and remote-free batching are optional, not correctness dependencies.

## 3. Architecture

```mermaid
flowchart TD
 A[P2300 / TS / VES] --> B[Resource API and PMR]
 B --> C[Typed pools / scratch / flow / vector resources]
 C --> D[Worker-local heaps and slabs]
 D --> E[Remote free and shared transfer layer]
 E --> F[Extent manager]
 F --> G[Linux virtual memory backend]
 H[Control plane: budgets, pressure, telemetry, SMT] -. policy snapshots .-> D
 H -. reclamation .-> F
```

Data plane SHALL avoid policy computation, expensive counter collection and unbounded maintenance. Control plane SHALL publish immutable or atomic policy snapshots and SHALL NOT mutate owner-exclusive lists directly.

## 4. API contracts

MEM-API-001: Verify repository naming conventions before adopting the proposed namespace `sched_flow::memory`.

```cpp
enum class lifetime { task, batch, operation, flow, persistent, unspecified };
enum class domain { general, task, vector, io, shared };
enum class latency_class { normal, sensitive, background };
struct allocation_properties {
    lifetime expected_lifetime = lifetime::unspecified;
    domain memory_domain = domain::general;
    latency_class latency = latency_class::normal;
    bool cross_worker = true;
};
class memory_resource {
public:
    virtual void* allocate(std::size_t bytes, std::size_t alignment,
                           allocation_properties = {}) = 0;
    virtual void* try_allocate(std::size_t bytes, std::size_t alignment,
                               allocation_properties = {}) noexcept = 0;
    virtual void deallocate(void*, std::size_t, std::size_t) noexcept = 0;
    virtual bool is_equal(const memory_resource&) const noexcept = 0;
    virtual ~memory_resource() = default;
};
```

MEM-API-002: allocate throws bad_alloc on exhaustion; try_allocate returns nullptr. Validate alignment, zero-size semantics and arithmetic overflow. Deallocation SHALL NOT require successful new allocation.

MEM-API-003: Provide system_resource, scheduler_resource, worker_resource, scratch_resource, flow_resource, vector_resource, object_pool<T>, standard allocator adapter and PMR adapter. Document equality, propagation and thread-safety contracts. Worker resource permits owner-local allocation and concurrent deallocation; external threads use shared resources.

MEM-API-004: Separate resource handle lifetime from backing control state. Document required handle lifetime; scheduler shutdown SHALL NOT invalidate externally owned operation states.

## 5. Allocation elimination

MEM-ELIM-001: Inventory allocation sites and remove unnecessary dynamic operation states.
MEM-ELIM-002: Embed intrusive nodes only when queue membership and lifetime permit.
MEM-ELIM-003: Prefer bounded containers and buffer reuse on hot paths.
MEM-ELIM-004: Small-buffer optimization SHALL preserve alignment, lifetime and exception safety.

## 6. Size classes and slabs

| Requested bytes | Class granularity | Candidate slab |
|---|---:|---:|
| 1–128 | 16 B | 16 KiB |
| 129–256 | 32 B | 16 KiB |
| 257–512 | 64 B | 32 KiB |
| 513–1024 | 128 B | 32 KiB |
| 1025–2048 | 256 B | 64 KiB |
| 2049–4096 | 512 B | 64 KiB |
| Above 4 KiB to 128 KiB | Medium extent classes | 128–256 KiB candidate |
| Above 128 KiB | Extent allocation | Variable |

MEM-SLAB-001: Bounded size-class mapping SHALL account for alignment.
MEM-SLAB-002: Track owner, size class, capacity, outstanding allocations and state. Separate owner-local and remote-mutated metadata by cache line where practical.
MEM-SLAB-003: Use bounded address-to-slab lookup via aligned segments or radix directory. Protect metadata lifetime and address reuse. Avoid mandatory per-object headers when safe lookup is available.

## 7. Worker heaps

MEM-HEAP-001: Nonempty local slab allocation SHALL require no syscall, global lock, global atomic RMW, topology lookup or metadata allocation.
MEM-HEAP-002: Ownership follows worker identity, not current CPU. Migration SHALL remain safe.
MEM-HEAP-003: External threads SHALL NOT mutate another worker's exclusive state.

## 8. Remote deallocation

MEM-REMOTE-001: Publish to stable slab ownership endpoint. Start with immediate publication and a synchronized reference implementation.
MEM-REMOTE-002: Establish release/acquire synchronization; complete object destruction before publication. Document linearization points.
MEM-REMOTE-003: Prove ABA safety, delayed-producer safety, metadata lifetime and retirement safety before adopting lock-free algorithms.
MEM-REMOTE-004: Optional staging SHALL have object and byte limits, explicit flush, idle/batch/retirement publication, and immediate fallback for external threads. A soft deadline is not a hard progress guarantee.
MEM-REMOTE-005: Collection SHALL remain possible when the original worker is idle or retired.

Block states: available -> allocated -> local-free OR remote-pending -> reusable. Exactly one state per block. A block cannot be reused until publication and collection complete.

## 9. Retirement and reclamation

Slab states: active -> retiring -> abandoned/adopted -> reclaimable -> released. Direct retirement-to-reclamation is allowed when safe.

MEM-LIFE-001: Reclamation requires zero live allocations, zero pending remote blocks, zero transfer/staging references, zero metadata access protections, and exclusive reclamation ownership. Equivalent accounting is acceptable only with a proof.
MEM-LIFE-002: Retirement stops local allocation, flushes staging, releases transferable cache entries and transfers outstanding slabs to stable ownership.
MEM-LIFE-003: Adoption has exactly one owner and preserves addresses and remote endpoints.
MEM-LIFE-004: Distinguish worker shutdown, execution shutdown, resource shutdown and final control-state destruction.

## 10. Region resources

MEM-REGION-001: Scratch uses bump allocation, generation-bound checkpoints, rewind and reset. Reset requires no live references and completed destruction; restrict automatic reset to trivial objects or provide destructor tracking.
MEM-REGION-002: Task completion alone does not establish scratch lifetime termination.
MEM-REGION-003: Flow regions require explicit completion of dependent operations, cancellation handlers, callbacks and external references.

## 11. Extent manager and Linux backend

MEM-EXTENT-001: Support aligned allocation, splitting, coalescing, retention, purge and release. Prefer explicit sharded synchronization to unproven lock-free trees.
MEM-EXTENT-002: No blocking extent operation under scheduler queue or core-permit locks.
MEM-EXTENT-003: Report mapped, requested live, usable live, free, metadata, padding and retained bytes; residency is separate.

| Operation | Linux interface |
|---|---|
| Reserve / release | mmap / munmap |
| Permissions | mprotect |
| Explicit preparation | MADV_POPULATE_WRITE |
| Lazy discard | MADV_FREE |
| Immediate discard | MADV_DONTNEED |
| Hugepage preference / exclusion | MADV_HUGEPAGE / MADV_NOHUGEPAGE |

MEM-VM-001: Feature-detect optional operations and provide safe fallback. Distinguish reservation, accessibility and residency.
MEM-VM-002: Prepare latency-sensitive pages explicitly outside hot paths; no hard real-time claim.
MEM-VM-003: Group suitable allocations into 2 MiB-aligned regions; selective THP, normal-page fallback. Avoid partial purge of dense hugepage candidates.
MEM-VM-004: Registered io_uring buffers remain valid until unregistration and dependent I/O completion.

## 12. Scheduler maintenance and SMT

MEM-MAINT-001: Integrate at existing batch completion, idle, wakeup, retirement, shutdown and pressure events. Avoid unnecessary per-task callbacks.
MEM-MAINT-002: Bound work by remote blocks, slabs and transfer batches, plus a soft time budget. Mandatory progress overrides optional maintenance deferral.
MEM-MAINT-003: Validate lock ordering against repository. Conceptual order: control plane -> extents -> transfer -> slab. No scheduler lock nesting without reviewed protocol.
MEM-SMT-001: Consume core-permit snapshots; never modify permits from allocator.
MEM-SMT-002: Physical-core transfer caches are optional and must outperform topology-independent transfer on relevant workloads.
MEM-SMT-003: Discover sibling topology dynamically; tolerate affinity restrictions and migration.

| SMT occupancy | Optional maintenance |
|---|---|
| TS + TS | Normal |
| TS + VES | Reduced |
| VES + VES | Minimal |
| Idle sibling | Opportunistic, subject to interference |

## 13. Unified budget and adaptive capacity controller

### MEM-BUDGET — authoritative accounting and admission

Define B as the internal cache-credit limit, not a process RSS limit. Charge usable block bytes (including size-class rounding) once. Track live bytes, metadata, unused slab space and retained extents separately; these are not bounded by B. Optional remote staging and transfer caches consume B. Mandatory remote returns that cannot obtain credit SHALL remain in a separately reported retirement/return state and SHALL NOT be admitted to reusable caches until credit is obtained. Such returns cannot fail or allocate metadata; use existing block storage and stable ownership endpoints. Do not conceal this backlog: report its bytes and age and drain it through mandatory maintenance. A separate retained-memory limit is advisory unless independently enforced.

For each owner i, maintain committed credit G_i and used credit U_i (including reserved but unpublished cache admissions). Require U_i <= G_i and sum(G_i) <= B at every admission under a stable budget. Transfer credit moves atomically or via a charged escrow; never release source credit before destination ownership is secured. A transfer that cannot reserve destination credit may bypass caching. Local allocation consumes cached blocks and returns local used credit; local free can reuse available local credit without global atomic operations. Refills reserve credit before publication. Grant changes are serialized by the control plane; owner acknowledgements use release/acquire ordering. Do not reuse credits until all in-flight admissions under the old grant are reconciled.

For a budget cut below committed credit, enter debt mode: freeze new grants and cache admissions until reconciliation, drain excess and report max(0,sum(G_i)-B). Acknowledge only after U_i fits the reduced grant and old-generation reservations cannot publish. Do not claim instantaneous compliance with a newly reduced budget. No debt is permitted for a stable budget. Pressure policy is a single state machine NORMAL -> PRESSURE -> RECOVERY -> NORMAL; the pressure detector supplies state, the capacity controller supplies targets, and owners execute drains. The extent manager alone decides safe physical purge. No independent capacity feedback loop is permitted.

### MEM-CTRL — deterministic epoch protocol

1. Capture a coherent generation-tagged snapshot of topology, counters, policy, budget and acknowledgements. Invalid samples do not advance EWMA or residence; emergency budget and pressure handling still runs.
2. Reserve transfer quota from B, capped by configured transfer maximum and demand; distribute worker floors and discretionary capacity from the remainder. Unused transfer quota returns to the worker pool. Apply the same checked accounting to transfer quota changes. Infeasible worker floors use the same hierarchical fairness solver as discretionary targets.
3. Compute independent target grants with the solver below. Use integer weights, bounded scratch and checked multiply/divide (wide intermediates or equivalent). Stable IDs include lifetime generations. A topology change resets affected sample baselines and invalidates outstanding proposals, not outstanding credit obligations.
4. Project existing grants onto hard constraints; mandatory reductions bypass residence and step. Apply voluntary decreases, wait for owner acknowledgements, then distribute eligible growth fairly from available credit. Never block the scheduler waiting for acknowledgements; continue on later epochs.
5. Publish generation-tagged grants and diagnostics. Stale ACKs cannot release credit twice. No allocations or locks inside the pure solver; synchronization belongs to the publisher and ledger.

### Findings
The existing controller reserves floors then consumes discretionary bytes in caller order. With two slots at 10, floor 0, maximum 20, demand 1000, residence eligible, step 2 and budget 22, it grants 12/10 rather than 11/11. Existing disabled-mode tests deliberately encode ordered clipping; preserve them. The controller does not enforce actual allocator occupancy.

### Target model
Use stable worker IDs and physical-core IDs derived from effective affinity and topology, never array index or CPU/2. TS and VES have equal default weights; explicit positive integer weights may be configured. Transfer caches form a separate group with explicit bounded quota, not one group per producer. Unknown topology uses one group per worker. Freeze topology for an epoch; reject stale samples. All quantities are bytes or a common allocation quantum; round down and leave unusable remainder unallocated.

For each worker slot floor f=min(minimum,maximum), cap m, current c=clamp(capacity,f,m). Under pressure return zero immediately, reset residence, retain demand. Disabled mode preserves legacy controller behavior, including ordered clipping; the allocator admission ledger still enforces the hard limit. Reject malformed input without mutation. Reserve floors using capped max-min if infeasible, otherwise reserve all floors. Hard budget and maxima override step and residence.

For remaining budget D, compute a fair target independently of current grants. For each group g define upper bound U_g=sum of requested discretionary capacities (saturating at D), weight W_g=1 by default. Solve x_g=min(U_g,lambda*W_g), with sum x_g=min(D,sum U_g). Within each group solve the same equation for its workers with their configured weights. Use integer water filling, checked arithmetic and stable ID ordering; distribute residual quanta by rotating stable-ID rank using explicit epoch (never wall clock). Equal eligible weights and bounds differ by at most one quantum at the target. An SMT pair shares one core entitlement; a single active sibling may consume the unused entitlement. This is a policy choice, not a measured hardware optimum.

### Signals and dynamics
Use interval counter deltas, reject resets and missing samples rather than interpreting as zero. Normalize refill misses by allocation attempts, utilization by cache capacity (zero capacity with misses is a bootstrap signal), overflow by frees. Overflow alone indicates excess supply, not demand. Remote free backlog is charged once to the destination transfer queue; worker demand counts only actual refill misses, not the same backlog. Track credited remote pending bytes as occupancy, not as available credit; uncredited mandatory returns remain outside reusable caches and are separately reported. Proposed score = (3*refill + utilization)/4 for worker caches; transfer demand uses queue occupancy and drain deficit. Clamp each to 0..1000. These weights are initial hypotheses. EWMA uses fixed-point state with alpha=1/4; retain fractional precision. High >600 requests maximum, low <400 requests floor, middle retains previous request. Residence counts valid epochs since last effective voluntary adjustment; initial adjustment obeys same rule. Pressure bypasses smoothing. Recovery requires consecutive valid pressure-free epochs (initial proposal: 2).

Compute hard-feasible baseline first, then target. Move toward target by at most step per slot when residence permits. Apply decreases first; growth consumes only remaining budget, using fair water filling among eligible deficits. Rebalance saturated high-demand slots even if all are requesting growth; otherwise an old monopoly persists. Reset residence only on actual voluntary change. Stable demand and positive step converge to target up to quantization, assuming eligible epochs and no topology/budget changes; do not claim stability for arbitrary feedback. Zero step freezes voluntary changes. No dynamic allocation, locks or I/O in controller: caller supplies scratch spans, validate lengths before mutation. Complexity target O(n log n + n log B), never loop per byte.

### Integration contract
Single writer publishes generation-tagged immutable proposals. Owner drains local caches and acknowledges released bytes; transfer ownership uses one accounting token per extent. Do not grant new credit before shrink acknowledgement. Count admitted local/transfer cache bytes plus in-flight reservations against hard budget as defined above. On budget cut below current occupancy block new cache admissions, drain, report debt; cannot promise instantaneous physical reclamation. Pressure routes frees to existing safe fallback. Reject stale acknowledgements and topology generations. Keep existing static allocator and release gates unchanged.

### Regression matrix
- Equal high demand, budget 22, two 10-byte slots: 11/11; reverse order.
- Four equal slots, budget 42, requests 12 each: 10/11 each, sum 42; rotate remainder over epochs in full model.
- Infeasible floors, zero budget, SIZE_MAX, empty spans, mismatched spans, floor above max.
- Saturated asymmetric initial grants converge under persistent high demand in full model.
- One SMT pair and one single worker: equal core grants, siblings split core grant; reverse worker order; offline sibling.
- Zero step, clipped step, residence, alternating 400/600, sustained high/low, pressure and recovery.
- Remote free storm without refill misses must not increase worker demand; transfer backlog charged once; delayed drain ACK blocks growth.
- Disabled mode: all existing tests unchanged. Fuzz bounded sums via subtracting remaining budget; test determinism and permutation by stable ID.


## 14. VES and memory locality

MEM-VES-001: Explicit alignment (32 B AVX2, 64 B AVX-512 when required), reusable buffers, optional hugepage preference and batch allocation. Do not over-align every object.
MEM-VES-002: Prefetch only valid mappings and enable only with evidence.
MEM-VES-003: Move bulk zeroing and page preparation outside latency-sensitive paths; non-temporal stores require independent measurement.
MEM-VES-004: Reduce faults, coherence traffic and cache/TLB misses; do not claim control of DRAM bank placement or memory-controller scheduling.

## 15. P2300 integration

MEM-EXEC-001: Optional custom get_memory_resource environment query; not a mandatory P2300 interface.
MEM-EXEC-002: Selection precedence: explicit resource, environment, scheduler resource, system fallback.
MEM-EXEC-003: Preserve completion signatures, cancellation, exception guarantees and operation-state lifetime. Do not introduce undeclared error completions.
MEM-EXEC-004: Work stealing does not move existing allocations. New scratch allocations may use the executing worker resource.

## 16. Experimental configuration

Configuration semantics only; no TOML parser dependency required.

```toml
[memory]
backend = "system" # fixed and adaptive are opt-in until validated
global_cache_budget = "16MiB"
statistics = "sampled"
[memory.worker]
initial_cache = "128KiB"
minimum_cache = "32KiB"
maximum_cache = "512KiB"
[memory.slab]
small_limit = "4KiB"
medium_limit = "128KiB"
segment_size = "64MiB"
[memory.remote_free]
batching = false
batch_size = 32
staging_limit = "64KiB"
soft_flush_interval = "100us"
[memory.transfer]
core_cache_enabled = false
core_cache_capacity = "256KiB"
[memory.reclamation]
dirty_decay = "5s"
lazy_decay = "10s"
[memory.virtual_memory]
hugepages = "selective"
populate = "explicit"
rseq = false
[memory.maintenance]
soft_time_budget = "2us"
max_remote_blocks = 64
max_slabs = 4
max_transfer_batches = 4
[memory.controller]
enabled = false
interval = "100ms"
alpha = "1/4"
growth_threshold = 600
shrink_threshold = 400
recovery_epochs = 2
# Proposed starting values; validate before qualification.
step = "16KiB"
minimum_residence_epochs = 3
transfer_budget_max = "1MiB"
```

These are experimental values, not measured optima. Cache capacity excludes live objects, metadata, unused slab space and retained extents; admitted blocks are charged at usable size. Mandatory uncredited remote returns are tracked separately as specified in section 13.

## 17. Observability

Track allocation/deallocation counts, local fast path, remote free, pending bytes, refills, overflows, requested/usable live bytes, cached/retained/mapped bytes, abandoned slabs, maintenance duration, purged bytes and failures. Use owner-local counters and asynchronous aggregation; support disabled, sampled and detailed modes. Internal fragmentation = (usable - requested)/requested when requested > 0. External fragmentation requires extent occupancy and free-range distributions, not RSS alone.

## 18. Proposed repository layout

```text
include/sched-flow/memory/  # API, properties, pools, resources, PMR, environment
src/memory/                 # size classes, slabs, directory, heaps, remote free
                            # retirement, transfer, extents, maintenance, controller
src/memory/linux/           # virtual memory, topology, pressure, optional rseq
tests/memory/               # unit, concurrency, integration, fault injection, stress
benchmarks/memory/          # micro, scheduler, fragmentation, pressure, saturated SMT
docs/memory/                # architecture, ownership, memory ordering, configuration
```

Reconcile paths with repository conventions before implementation.

# Part II — Agentic implementation workflow

## 19. Discovery gate M00

Inspect AGENTS.md, nested instructions, docs/agent-execution.md, CMakePresets.json, toolchain files, TS/VES paths, operation-state ownership, core permits, existing memory-tail-latency mechanisms, benchmark/release manifests and sanitizer infrastructure. Record exact base commit. Produce allocation inventory, interface compatibility report, lock-order inventory, baseline results and dependency graph. Do not assume proposed interfaces exist.

## 20. Roles and isolation

Architect owns contracts and dependency decisions. API, heap, concurrency, VM, scheduler and benchmark agents own assigned files. Independent correctness and performance reviewers use separate worktrees and builds. Integration agent coordinates merges and release gates. No agent independently approves its own implementation.

Use existing CMake presets and `${sourceDir}/build/${presetName}` where applicable. Never share mutable build trees or CMake caches. Compiler cache sharing requires compatible keys. Initial resource policy: at most two heavy builds, 4–6 compiler jobs each, 20 GiB aggregate heavy-build budget, at least 6 GiB system reserve. Run performance benchmarks exclusively, without unrelated builds or indexing.

## 21. Task dependency graph

| ID | Deliverable | Dependencies |
|---|---|---|
| M00 | Repository audit | None |
| M01 | API contracts and system fallback | M00 |
| M02 | Size classes and slab directory | M01 |
| M03 | Linux VM backend | M01 |
| M04 | Worker-local heaps | M02, M03, M13b |
| M05 | Shared extent manager | M03 |
| M06 | Concurrent remote free | M04 |
| M07 | Scratch and flow resources | M01, M05 |
| M08 | Retirement and adoption | M06 |
| M09 | Vector resource | M05, M07 |
| M10 | P2300 and TS/VES integration | M08, M09 |
| M11 | Maintenance and reclamation | M05, M10 |
| M12 | Benchmarks | M00; final integration after M10 |
| M13a | Pure fair solver and controller regression tests (no integration) | M00 |
| M13b | Unified credit ledger, epoch protocol and ownership contracts | M01 |
| M13c | Integrate adaptive controller and optional caches | M11, M12, M13a, M13b |
| M14 | Independent release validation | All required tasks |

## 22. Machine-readable task contract

```yaml
task:
  id: M06
  title: Concurrent remote deallocation
  prerequisites: [M04]
  requirements: [MEM-REMOTE-001, MEM-REMOTE-002, MEM-REMOTE-003, MEM-REMOTE-005]
  ownership:
    allowed_paths: [src/memory/remote_free.cpp, tests/memory/concurrency/, docs/memory/memory_ordering.md]
    forbidden_changes: [unapproved_public_api, release_preflight, unrelated_scheduler_policy, weakened_tests]
  deliverables: [implementation, unit_tests, concurrency_tests, memory_ordering_analysis, benchmark_results]
  verification:
    independent_worktree: true
    sanitizers: [address, undefined, thread]
  completion:
    independent_review: required
    unresolved_correctness_issues: 0
```

Coordinator SHALL approve shared interface changes and resolve overlapping ownership before parallel work.

## 23. Implementation report

```yaml
implementation_report:
  task_id: M06
  base_commit: null
  result_commit: null
  status: implemented # not equivalent to verified
  requirements: {}
  changed_files: []
  tests: {passed: [], failed: [], skipped: []}
  commands: []
  benchmark_artifacts: []
  architectural_decisions: []
  assumptions: []
  known_limitations: []
  unresolved_risks: []
```

Reviewers SHALL publish independent reports with exact commits, commands, results and conclusions. Conflicts with repository contracts block the affected task until resolved. Never fabricate results.

# Part III — Verification

## 24. Mandatory invariants

| ID | Invariant |
|---|---|
| INV-001 | Each live allocation has one valid backing allocation |
| INV-002 | Each block has exactly one ownership state |
| INV-003 | Owner-exclusive state has at most one mutating owner |
| INV-004 | Remote producers cannot access reclaimed metadata |
| INV-005 | No slab reclamation with outstanding allocations or protections |
| INV-006 | Worker retirement preserves live allocations |
| INV-007 | CPU migration cannot corrupt state |
| INV-008 | Requested alignment is satisfied |
| INV-009 | Failed allocation leaks no partial reservation |
| INV-010 | Deallocation requires no successful new allocation |
| INV-011 | Hard internal cache budget is enforced |
| INV-012 | Optional maintenance cannot prevent mandatory progress |
| INV-013 | Region reset cannot invalidate live objects |
| INV-014 | Registered I/O memory is not reclaimed prematurely |
| INV-015 | Allocator locks introduce no scheduler lock cycles |
| INV-016 | P2300 completion semantics remain unchanged |
| INV-017 | Disabled allocator preserves existing behavior |
| INV-018 | Optional optimization failure has a correct fallback |

Each invariant requires a test, documented proof argument, or both.

## 25. Tests

Unit: class boundaries, zero size, over-alignment, overflow, exhaustion, split/coalesce, PMR equality, typed destruction, scratch checkpoints.

Concurrency: multiple remote producers, concurrent collection, delayed publication during retirement, adoption, address reuse, migration, external frees, shutdown with live objects, transfer/reclamation races and concurrent policy publication.

Fault injection: mmap and metadata failures, unsupported madvise, partial initialization, resource exhaustion, worker startup failure and shutdown during activity.

Run separate ASan, UBSan, TSan and leak-detection configurations where supported. Add custom allocator poisoning where necessary. Sanitizers do not replace concurrency reasoning.

## 26. Benchmark matrix

Compare existing sched-flow behavior, glibc malloc, TCMalloc, jemalloc, mimalloc, custom fixed and custom adaptive. Record versions, linking, build flags and configurations. Separate raw allocation tests from end-to-end scheduler tests.

| Dimension | Values |
|---|---|
| Allocation sizes | 16 B–128 KiB plus large extents |
| Producer/consumer | 1:1, N:1, 1:N, N:N |
| Remote frees | 0, 25, 50, 75, 100% |
| Workers | 1, 2, 4, 8, 16, 32 |
| Lifetimes | Fixed, mixed, heavy-tailed |
| Distribution | Uniform, bimodal, skewed |
| SMT | One or both siblings active |
| TS/VES | 100:0, 75:25, 50:50, 25:75, 0:100 |
| Vector ISA | AVX2, AVX-512 |
| Working set | L1, L2, LLC, DRAM |
| Pressure | Normal, constrained, reclaim-active |
| Load | Continuous, periodic, burst-idle |
| Worker lifecycle | Stable, repeated retirement |

Saturated SMT SHALL maintain runnable work throughout measurement. Include allocator-heavy TS, compute-heavy VES, streaming VES, remote ownership transfer and reclamation.

Factorial comparison: allocator {existing, custom fixed, custom adaptive} × core permits {fixed, adaptive}. Measure allocation/deallocation and task/queue latency, throughput, RSS, mapped/live/retained bytes, fragmentation, cycles, instructions, cache/TLB misses, faults and migrations. Report unsupported PMU events as unavailable.

## 27. Statistical methodology

Initial protocol: 10 s warm-up, at least 30 s measurement, at least 15 independent repetitions per primary configuration; at least 30 min for long-duration reclamation tests. Randomize or counterbalance run order. Report effect sizes and 95% confidence intervals using independent runs or appropriate time blocks. Include open-loop workloads to expose coordinated omission. Do not claim reliable p99.99 without adequate observations and uncertainty analysis. Record commit, compiler, flags, kernel, topology, affinity, frequency policy, THP, memory configuration, thermal conditions and background activity. Never silently remove outliers.

## 28. Acceptance gates

G0: Existing architecture and contracts preserved.
G1: All invariants reviewed; existing tests, concurrency, fault injection and shutdown tests pass; no known corruption or races; independent review complete.

G2: Proposed non-regression margins, requiring approval before release-policy adoption:

| Metric | Maximum regression |
|---|---:|
| Scheduler throughput | 2% |
| Task p99 | 5% |
| Task p99.9 | 5% |
| Peak RSS | 10% |
| Disabled allocator throughput | 1% |

Confidence intervals SHALL support the applicable non-regression claim.

G3: Research targets (not guaranteed results): local allocation p99 -15%; remote-free throughput +15%; mixed TS/VES throughput +5%; saturated SMT task p99.9 -10%. Select and record appropriate baseline before measurement. Optional mechanisms become defaults only after demonstrated benefit.

G4: Execute unchanged release preflight. New allocator checks supplement existing requirements; never weaken or bypass them.

## 29. Master directive

Implement in dependency order. Discover repository contracts first. Eliminate allocations before optimizing allocation. Establish a correct synchronized reference before lock-free optimization. Preserve execution semantics and resource lifetime. Treat topology, hints and counters as advisory. Document linearization points, ownership transitions, reclamation conditions and memory ordering. Use isolated implementation and reviewer worktrees. Record reproducible evidence. Stop affected work on unresolved contract conflicts. Do not claim performance gains or release readiness without independent verification.

Profiles: `system` for compatibility and baseline; `fixed` as first production candidate; `adaptive` experimental until validated.

## 30. References

Pinned controller sources (audit in M00):

- [Implementation](https://github.com/moeryomenko/sched-flow/blob/e67fe33f65a3940d9a896828306035c92a040771/src/memory/capacity_controller.cpp)
- [Documentation](https://github.com/moeryomenko/sched-flow/blob/e67fe33f65a3940d9a896828306035c92a040771/docs/memory/capacity-controller.md)
- [Tests](https://github.com/moeryomenko/sched-flow/blob/e67fe33f65a3940d9a896828306035c92a040771/tests/memory/capacity_controller.cpp)


- [TCMalloc design](https://google.github.io/tcmalloc/design.html)
- [TCMalloc tuning](https://google.github.io/tcmalloc/tuning.html)
- [jemalloc manual](https://jemalloc.net/jemalloc.3.html)
- [jemalloc tuning](https://github.com/jemalloc/jemalloc/blob/dev/TUNING.md)
- [mimalloc: Free List Sharding in Action](https://www.microsoft.com/en-us/research/publication/mimalloc-free-list-sharding-in-action/)
- [mimalloc documentation](https://microsoft.github.io/mimalloc/)
- [P2300R10](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p2300r10.html)
- [Linux madvise](https://man7.org/linux/man-pages/man2/madvise.2.html)
- [Linux PSI](https://docs.kernel.org/accounting/psi.html)
- [Linux cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html)

## 31. Limitations and decisions requiring approval

This document merges the allocator proposal dated 6 December and the capacity-controller proposal dated 7 December. The earlier stage-1 patch is not a complete implementation and is not required as an independent change; reconcile it with M13a before applying. It is not a verified repository patch. Current source code, references and benchmarks have not been independently rechecked in this consolidation. The sequential clipping defect is a finding reported in the earlier controller review, not a newly reproduced result. The remote-return accounting boundary, transfer quota priority and equal physical-core weights are explicit design choices requiring review. No compilation or tests were run. API names, file layout, budgets, thresholds and task boundaries are proposed. The default profile is conservatively set to system until the custom implementation passes gates. No repository files were modified.
