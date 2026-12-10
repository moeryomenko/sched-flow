# Local performance research results

The Ryzen 7 7800X3D host exposed 16 permitted logical CPUs. The native
io_uring discovery probe returned 65 supported opcodes with host access and
permission denial inside the sandbox. Capability and measurement status are
recorded independently.

The native profiling smoke on the existing SMT fixture produced all 12
counter readings, including multiplexed counters. The overhead pilot used
eight counterbalanced allocator pairs with 10,240,000 operations per run.
Mean paired wall-time overhead was 4.40%, with a bootstrap 95% interval
from 1.29% to 7.72%. This describes the local pilot. The mixed per-thread
recording retained cycles and reported IBS as unavailable in that scope.
System-wide IBS sampling was `NOT_RUN`. The scheduling tracepoint was
inaccessible under the tested permissions.

The native CPU mixed-workload comparison passed qualification and
calibration, then attempted 16 demand-versus-next prefetch pairs. The
scorer observed 11 eligible pairs and flagged five for exceeding the
existing 250 µs producer-lag check. The comparison and release verdicts
were `INCONCLUSIVE`. The frozen configuration and all attempted captures
are stored locally in
`.agent/tasks/sched-flow-9kt.4/local-baseline-final/`. The initial
qualification failure and earlier stopped attempt have separate retained
directories. See [the reproduction commands](../experiment-protocol.md).

A repeat of the same frozen inputs verified the final evidence writer.
It retained 16 receipts and a hardware capability manifest with its own
digest. It also returned `INCONCLUSIVE`, with 11 observed and five invalid
pairs. The repeat reused the original cohort for pipeline verification
and is excluded from independent confirmation.

## Independent memory access chains

The local 1 MiB pointer-chase comparison used 16 fresh process pairs with
1,048,544 accesses per arm. The 32-chain arm delivered a median of 10.68
times the timed access throughput of the single-chain arm. The exact
two-sided sign interval was 9.72–11.27 times at the predeclared 95%
confidence level. This measures the benefit of independent accesses
in the fixture. The measurement does not count outstanding loads.
The plan, design, and raw evidence are retained in
`.agent/tasks/sched-flow-9kt.7/paired-1mib/`.

The 1 MiB single-chain interference experiment compared the same primary
worker in isolation and with a peer. Both placement comparisons retained
16 pairs with at least 90% overlap of the shorter timed window in the
shared arm. With an SMT sibling, the median shared-to-isolated throughput
ratio was 0.644 (95% exact interval 0.618–0.678), failing the 0.98 research
guardrail. With a separate physical core, the ratio was 1.036
(0.894–1.112), an inconclusive comparison. The receipts are retained
under `paired-siblings` and `paired-separate` in the same task directory.

### Full-cycle confirmation

Independent review found that a fixed access budget could underfill a
large nominal data array. The revised matrix traverses every position
and retains a nontrivial endpoint check. Eight new pairs per footprint
used the rebuilt candidate and matched one-chain and 32-chain access counts
within each footprint.

| Timed footprint | Median throughput ratio | 95% exact interval |
|---|---:|---:|
| 16 KiB | 3.83 | 2.60–5.15 |
| 1 MiB | 11.83 | 8.39–13.75 |
| 48 MiB | 21.98 | 10.84–34.79 |
| 128 MiB | 19.15 | 17.20–21.96 |

The 48 MiB and 128 MiB measurements bracket the detected 96 MiB LLC.
The corrected candidate also measured 16 matched pairs for each peer
placement at 1 MiB. The local sibling ratio was 0.640 (0.627–0.689,
`FAIL`) and the separate-core ratio was 1.002 (0.953–1.048,
`INCONCLUSIVE`). The earlier results remain historical observations.
Corrected candidate artifacts are under `full-cycle-*` in the same task
directory. Its phase-counter smoke passed, and the IBS request remained
`UNSUPPORTED`.

## Raw storage registration comparison

On the local ext4 scratch filesystem, the raw liburing reference completed
16 matched direct mixed-I/O pairs at 4 KiB and depth 16, with 128 blocks
per arm. The registered file-and-buffer profile had a median submit-reap
throughput ratio of 1.021 relative to ordinary I/O (95% exact interval
1.009–1.090). It passed the frozen 0.98 research guardrail. Registration
cost is outside the measurement interval. The paired design and captures
are retained under `.agent/tasks/sched-flow-9kt.14/registered-pair/`.

A fresh 16-pair cohort on the final storage binary had a median ratio of
1.036 (95% exact interval 0.980–1.181). Its lower bound was slightly below
0.98, so the exact-candidate result was `INCONCLUSIVE`. A separate
unscored diagnostic captured submitting-thread cycles per transferred
byte. The cancellation smoke reaped both CQEs and verified the read
after it completed before the cancel request took effect.

After the storage buffer-lifetime correction, a third, fresh 16-pair cohort
returned a median ratio of 1.036 (95% exact interval 0.914–1.186), again
`INCONCLUSIVE`. The corrected captures are retained under
`drain-correction-measurement` and `drain-correction-diagnostic` in the
storage task directory.

## Paired private TCP loopback

Eight pairs compared verified one-shot and multishot receive with three
concurrent 16 KiB streams. In both arms each connection completed all
eight scheduled frames on time. The exact paired aggregate goodput ratio
interval was 1.0–1.0, and the deadline failure difference was zero.
All per-connection guardrails passed at this operating point. The trial
leaves extreme latency comparisons unsupported and does not establish a
throughput advantage. Raw captures and the frozen input are under
`.agent/tasks/sched-flow-9kt.15/paired-loopback/`.

## Managed TS and registered VES affine lifecycle

Twelve fresh pairs at the approximately 100 µs direct calibration point
compared 128 operations per arm with 1,310,720 elements per operation.
Registered VES had a median throughput ratio of 0.195 versus the managed
TS continuation (95% exact interval 0.190–0.210). Process CPU per completion
had a median ratio of 4.965 (4.676–5.102). Both predeclared research
guardrails failed. Each arm verified the same affine result. The
comparison includes different runtime dispatch paths and their retries.
It does not isolate a cause or establish that a runtime change would help.
Raw receipts are under `.agent/tasks/sched-flow-9kt.5/affine-pair/`.

Independent review identified uncontrolled CPU placement in those
historical receipts and a separate cycle recording with different
calibrated geometry. The corrected candidate fixed one logical CPU for
all arms, checked placement in every capture, and reused the frozen
work count for diagnostic recording. A new 12-pair cohort at the same
1,310,720-element geometry found a throughput ratio of 0.197
(95% interval 0.194–0.202) and CPU cost ratio of 5.076 (4.949–5.188).
Both research guardrails failed. The matched standalone diagnostic
collected 387 VES and 107 TS cycle samples, including setup and
verification. Candidate evidence is in `affine-final-pair/` and
`affine-final-cycles/` in the same task directory.

## Runtime demand and next-address prefetch

Two fresh fixed-policy experiments stopped during calibration. Their
captures completed all eight operations with no trace loss, but the
producer-lag gate rejected a capture in each run. A third fresh cohort
froze a different separate-core placement, with CPU 6 executing the
fixture and CPU 7 producing offers on this host. Qualification passed.
The unchanged scorer observed 13 pairs and invalidated three on
producer lag. The demand-versus-next comparison was `INCONCLUSIVE`.
Retained evidence is under
`.agent/tasks/sched-flow-9kt.13/fixed-prefetch-alt-placement-evidence/`.
The two calibration attempts remain in separate directories. The raw
fixed-policy artifacts were verified. The exact executable from that
historical capture is no longer available for replay. See the
separate controller and lookahead observations below.

## Saturated SMT placement

Ten counterbalanced blocks compared a mixed scalar/pointer-chasing TS
class with AVX2 FMA work on VES, using two permits per
participating physical core. The 50 independent measurement processes
completed successfully after five qualification captures. Each
placement ratio uses same-class isolation on the same physical core
as its denominator.

| Placement | Aggregate completion ratio | TS completion ratio | VES completion ratio | VES p99 ratio |
|---|---:|---:|---:|---:|
| SMT siblings | 0.574 (0.557–0.578) | 0.686 (0.660–0.690) | 0.492 (0.482–0.498) | 1.068 (1.053–1.095) |
| Separate physical cores | 0.993 (0.975–1.005) | 0.983 (0.942–1.012) | 1.0000 (0.9995–1.0003) | 1.001 (0.999–1.001) |

Ratios are paired medians with 95% exact sign intervals. The
sibling comparison failed its throughput guardrails and the VES
p99 guardrail. Separate-core aggregate throughput was inconclusive
at the frozen 0.98 floor. No confirmed retirement gap exceeded the
10 ms budget. Jain fairness across the normalized isolation ratios
ranged from 0.967 to 0.976 for siblings and 0.999 to 1.000 for
separate cores. These closed-loop results describe the tested
geometry and fixed-two-permit policy. The frozen design, trace
captures, and report are under
`.agent/tasks/sched-flow-9kt.6/matrix-run-measurement/`.

The archive verifier rebuilt the SMT decision from all 55 native traces
and agreed with the original report. Short native qualification also
passed for all three permit policies in both the saturated and fixed-rate
profiles. Those qualifications produced zero paired blocks and carry
`NOT_RUN` statistical status.

## Counter layout and operation-state contention

Ten paired runs per placement compared cache-line-padded with packed
counters at matched CPU placement and update counts. The sibling
comparison passed, with median throughput 6.944× (95% exact interval
6.083–7.148) and CPU cost 0.143× (0.140–0.164). On separate physical
cores the median throughput was 3.837× (2.068–6.336). CPU cost was
inconclusive because its interval, 0.154–1.070, crossed the 1.05
guardrail.

Two private static operation slots failed throughput and CPU-cost
guardrails against one shared slot in both placements. Median
operation throughput was 0.517× (0.490–0.542) on separate cores and
0.508× (0.503–0.519) on siblings. Reservation retries and the backing
layout both contribute to this comparison. Separate diagnostics
captured 12 events per arm, with process-wide normalized cycles and
instructions. All evidence is under
`.agent/tasks/sched-flow-9kt.11/paired-designs/`.

## Prefetch lookahead and controller observations

Eight fresh pairs per footprint compared four-chain demand loads
against two-load lookahead. Both comparisons were inconclusive for
access throughput. The candidate-to-demand medians and exact 95%
intervals were 0.973 (0.748–1.372) at 1 MiB and 0.946 (0.886–1.127)
at 128 MiB. All compared endpoints matched.

Two adaptive-next cohorts stopped at qualification under the existing
producer-lag gate. Each adaptive candidate still observed 18 usable
controller windows and kept the registered next-address variant for
all 64 probe dispatches. No paired policy decision was made. Their
native receipts and the lookahead cohorts are under
`.agent/tasks/sched-flow-9kt.13/`. A separate CPU 4/7 cohort also failed
candidate qualification, with zero trace loss and 762 µs maximum
producer lag. Its paired evaluation is `NOT_RUN`.

## Initial allocator capacity comparison

Eight held-out pairs compared fixed and adaptive resources on SMT
siblings with 256 byte objects and a planned 50% remote-free fraction.
All allocation requests succeeded in both arms. Adaptive throughput
was 0.285× fixed throughput (95% exact interval 0.252–0.749), failing
the fixture's throughput guard. The adaptive arm advances and samples
the controller on every batch. That cadence and the background
maintenance cost are part of the measured fixture. Separate tests
are needed to attribute the difference or apply it to production
scheduling. Raw evidence is under
`.agent/tasks/sched-flow-9kt.8/native-sibling-pair/`.

The revised capacity fixture retained objects across rounds in two
additional eight-pair cohorts. The mixed case freed 100 cross-round
objects per capture and the heavy-tailed case freed 52. All allocation
requests succeeded. Adaptive throughput was inconclusive in both
comparisons. The paired medians were 1.024× (95% interval 0.090–10.354)
for mixed lifetimes and 0.472× (0.204–3.006) for heavy-tailed lifetimes.
The short batch duration leaves substantial relative timing variation.
The receipts are under `.agent/tasks/sched-flow-9kt.8/cross-round-mixed/`
and `cross-round-heavy-tailed/`.

## Allocator budget transitions

The reduction and recovery cases each completed eight qualified
fixed/adaptive pairs with no allocation failures. Throughput was
inconclusive in both cases. In all adaptive reduction captures,
lowering the target from 327,680 to 81,920 bytes produced 49,152 bytes
of sampled debt. The remaining samples were debt-free starting one
round after the change. Restoring the target to 327,680 bytes raised
sampled commitment from 81,920 to 163,840 bytes in the transition
round, with no sampled debt. The results describe this control
cadence and workload. Raw evidence is under
`.agent/tasks/sched-flow-9kt.8/phase-budget-reduction/` and
`phase-budget-recovery/`.

## Allocator worker retirement

All eight fixed/adaptive pairs completed the planned workload with zero
allocation failures. In every capture the last owner retired at round
50 and a surviving owner freed the retired owner's retained object.
The median adaptive/fixed throughput ratio was 0.490×, with a 95%
paired interval of 0.372–13.760. The throughput result was
`INCONCLUSIVE` at the frozen 0.98 floor. Raw evidence is under
`.agent/tasks/sched-flow-9kt.8/phase-worker-retirement/`.

## Allocator placement with explicit core groups

The fixed/adaptive comparison completed eight pairs each on SMT siblings
and separate physical cores, with zero allocation failures. The
adaptive/fixed throughput ratios were 0.311× (95% paired interval
0.262–0.373) on siblings and 0.504× (0.380–0.659) on separate cores.
Both comparisons failed the frozen 0.98 throughput floor. Adaptive
timing includes one controller update per batch. These comparisons
estimate the performance of that policy and cadence at each placement.
Raw evidence is under
`.agent/tasks/sched-flow-9kt.8/explicit-topology-sibling/` and
`explicit-topology-separate-core/`.

## Per-owner credit replay

The diagnostic replay produced 80 records across 40 epochs, identical
across two executions. Four owners with equal demand converged to 64
bytes each under the 256-byte ceiling before pressure and after
recovery. When the target fell to zero, three owners reconciled
immediately. The owner holding cached credit retained its 64-byte
commitment until it returned the cached bytes in epoch 19. Its
acknowledgement cleared the remaining debt. This replay establishes
controller accounting for the scripted sequence. Raw evidence is in
`.agent/tasks/sched-flow-9kt.8/credit-diagnostic.jsonl`.

## Large allocator objects

After adding the matched shared scheduler route, all 33 planned cases
passed qualification at 100 batches. The 1 MiB case completed eight
paired runs with zero allocation failures. Both arms completed 400
system-backed allocations per capture. The adaptive/fixed throughput
ratio was 0.875× with a 95% paired interval of 0.162–6.154 and an
`INCONCLUSIVE` verdict. This fixture verifies endpoint payloads and
allocation routing. It does not measure whole-object residency or
bandwidth. Evidence is under
`.agent/tasks/sched-flow-9kt.8/staged-qualification-correction1/` and
`shared-system-1mib/`.

## Extent reclaim under cgroup v2 pressure

The fixed and adaptive fixtures each qualified under stable, increasing,
sudden, and removal profiles in dedicated local cgroups with a 32 MiB
high threshold, a 96 MiB hard limit, and zero swap. Active stages
observed leaf-local high events and positive PSI stall time while the
fixture ran. The removal stages recorded neither signal after release.
Every qualified stage verified extent residency loss and reuse,
alongside worker allocation, remote free, and retirement.

The adaptive stable profile missed the required pressure signal in one
stage on two attempts. The successful run used eight cycles per stage
and zero additional MiB of headroom after baseline calibration. Its
two active stages recorded 768 and 529 high events, respectively.
These were pressure qualification diagnostics. The differing stimulus
and cycle counts preclude a paired throughput comparison. Raw evidence
is under `.agent/tasks/sched-flow-9kt.9/`.

## Remote-free route and traffic comparisons

Eight paired runs per placement compared ring returns with owner-local
frees. On separate physical cores the ring arm's median throughput
ratio was 0.783× (95% exact paired interval 0.441–0.896), below the
0.98 floor. On SMT siblings the median was 0.666× (0.520–1.659), with
an inconclusive verdict. The fixture measures batches with explicit
barriers and owner drainage.

The continuous/bursty comparisons for ring, fan-in, and fan-out each
had eight pairs. All three passed the oldest-age increase guardrail
and were inconclusive for throughput. Both retirement qualifications
verified the successor drained exactly the pending batch. Raw evidence
is under `.agent/tasks/sched-flow-9kt.10/verified-*/`.

The remote-free fixture's barrier was corrected after independent
review to publish one stop decision for each round. The corrected
candidate passed both retirement qualifications and completed eight
fresh pairs per contrast. Its ring/local ratios were 0.626×
(0.518–0.878, FAIL) on siblings and 0.338× (0.040–1.086,
INCONCLUSIVE) on separate cores. In the burst comparisons, fan-in
throughput failed at 0.775× (0.209–0.900); ring and fan-out were
inconclusive. Only fan-out passed the age guardrail in the corrected
cohort. All intervals are 95% paired intervals. The two cohorts show
substantial variability. Corrected receipts are under
`.agent/tasks/sched-flow-9kt.10/correction1-*/`.

## Hosted scheduler scenario qualification

Idle, single-CPU restricted, oversubscribed, SMT sibling and separate
core runs all returned every offered completion across their inherited
CPU masks. A dedicated cgroup capped at 10% of one CPU delivered
16,000 completions with 30 observed throttled periods. These were
qualification runs with causal latency left `NOT_RUN`.

## Integrated mixed-latency service

Steady and phase-transition loopback runs verified all 16 TS and 16 VES
responses per run with no deadline misses. In a separate burst with a
20 ms receive pause, the fixture attempted 32 requests of each class.
Each class completed 24. TS missed 24 deadlines and VES missed 20,
including the rejected offers. TCP returned 16 no-effect send
rejections. These are qualification receipts under
`.agent/tasks/sched-flow-9kt.16/host-mixed-service-*/`.

## Managed overload with cancellation and reclaim

The 32-offer managed overload run verified five completed DAGs, two
accepted cancellation completions and 25 runtime admission rejections.
The allocator reclaimed and reused 32 tracked base pages during the
offer window. A separate burst retired four canceled flows and
rejected the other 28 offers, so it was invalid for the useful-work
qualification. Both captures are retained under
`.agent/tasks/sched-flow-9kt.16/managed-verified-overloaded-service-*/`.

## TS/VES in-memory analytics

The local above-LLC analytics qualification replayed a 108 MiB input
on a CPU with 96 MiB of LLC. It verified all eight TS and eight VES
completions and all their deadlines. The capture establishes the
working-set geometry and useful work. This run did not measure the
share of accesses served from DRAM. Evidence is under
`.agent/tasks/sched-flow-9kt.16/host-analytics-steady/`.

## Worker-local allocator reference experiments

Four physical-core workers completed the same seeded size mix and
32-object live bound in the shared scheduler resource and each
reference. Over eight pairs per reference, median reference throughput
relative to the shared scheduler resource was 9.219× (95% paired
interval 4.171–11.175) for jemalloc 5.4.0_0 and 23.344×
(3.178–27.067) for gperftools TCMalloc 2.19.3. These figures characterize
this shared-resource fixture with local allocate/free operations.
They leave per-worker caches, remote returns, and resource retention
as separate experiments. Raw evidence is under
`.agent/tasks/sched-flow-9kt.17/allocator-*-pair/`.

## Optional task-scheduler reference

Eight paired runs each compared oneTBB 2023.2.0 and the hosted
Sched-Flow fixed pool with the same bounded independent tasks and
one outstanding task per submitter. Median oneTBB/Sched-Flow
throughput was 1.442× (95% paired interval 1.281–2.002) on one worker
and 3.420× (2.981–4.449) on four workers. These timings include the
respective external waits and cover closed-loop completion only.
Raw evidence is under
`.agent/tasks/sched-flow-9kt.17/scheduler-onetbb-pair-*/`.

## Optional vector kernel reference

Highway 1.4.0 selected 16 float lanes and the installed Sched-Flow
AVX2 kernel used eight. Both matched the element-by-element
reference. Eight pairs at each worker count gave a median
Highway/Sched-Flow throughput of 1.179× (95% paired interval
0.847–1.318) on one worker and 0.764× (0.240–1.444) on four workers.
Both were inconclusive. The comparison covers affine kernel work
only. Receipts are under
`.agent/tasks/sched-flow-9kt.17/vector-highway-pair-*/`.

## Local Clang LTO pilots

The baseline, ThinLTO, full LTO, and instrumented PGO builds all
completed using Clang and LLD 23.1.5. Both LTO variants passed the
managed-TS throughput and CPU-cost guardrails in eight pairs each.
Median throughput ratios were 1.002× for ThinLTO and 1.015× for full
LTO. Both variants were inconclusive for dependency-chain and
affine-VES throughput. All paired useful-work checksums matched.

LLVM MCA estimated one cycle of reciprocal throughput for the
isolated AVX2 multiply-add-store body. The baseline, ThinLTO, and
full LTO binaries produced the same extracted body. The model
omits control flow, cache misses, scheduler cost, and other parts of
the kernel. LLVM BOLT was unavailable on this host. Evidence is
under `.agent/tasks/sched-flow-9kt.18/measure-*/` and
`diagnostics-*/`.

The held-out open-loop TS-to-VES DAG also completed eight pairs for
each LTO variant. Both median on-time goodput ratios were 1.000×.
ThinLTO passed the goodput and deadline-failure guards. Full LTO
was inconclusive on both. The paired goodput intervals were
1.000–1.077 and 0.846–1.000, respectively.

### Held-out PGO evaluation

Clang and LLD 23.1.5 built the profile-use candidate from a separate
three-run training cohort. Profile-use flags applied to the runtime,
hosted runtime, and lifecycle driver targets. The DAG driver kept the
baseline compilation flags so it exercised the runtime change.

| Workload | Median goodput ratio | 95% paired interval | Verdict |
|---|---:|---:|---|
| Managed TS | 1.024 | 0.847–1.083 | INCONCLUSIVE |
| Dependency chain | 0.899 | 0.675–0.922 | FAIL |
| Affine VES | 1.007 | 0.924–1.226 | INCONCLUSIVE |
| Open-loop DAG | 1.000 | 1.000–1.375 | PASS |

Each contrast used eight fresh pairs. Dependency-chain CPU cost per
on-time completion rose to 1.115× (1.073–1.489). The DAG passed its
deadline-failure guard as well as its goodput guard. Keep baseline
flags given the dependency-chain regression. Evidence is under
`.agent/tasks/sched-flow-9kt.18/measure-r3-pgo-*/`.
