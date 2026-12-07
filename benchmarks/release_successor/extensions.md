# Successor native evidence extensions

These software inputs support the offline successor. The frozen v2 planner,
preflight, numerical rules, and decision paths remain available.

## Native inputs

The version 1 successor geometry validator binds an ordered cell, its
per-arm bounds, and the six calibration or eighteen held-out coordinates.
It takes an independently supplied adapter that projects the effective
controls and ordered offers for each block. The validator rejects reuse
across unrelated slots, cells, or phases. Signed requests, capture receipts,
and actual replay must establish those bindings before qualification.

The pressure runner accepts versioned memory and shutdown input markers.
Memory can permute physical unit indices and vary scheduled times within
bounded slots while preserving its demand and return ramp. Shutdown timing
offsets preserve the first two spacing anchors and the scheduled seal
boundary. The legacy markers continue to require their original schedules.
These input checks establish planned geometry. Native observation and
independent custody must establish executed work and actual shutdown phases.

The saturated SMT development runner accepts an opt-in successor version
with a 4 ms open-loop offer deadline. Its auditor checks the version and
deadline together. Legacy open-loop captures keep the 10 ms deadline.
A development block still needs an independently validated release
whole-arm adapter, observed saturation over the approved interval, and
the required exact populations.

## Metric qualification

`release-qualification-v4` uses the `release-metric-registry-v1` requirements
derived by the verifier from the authenticated score-plan role for an exact
held-out cell. Its registry distinguishes class, run and shutdown lifecycle
scopes, and binds each metric to exact observed sources and population floors.
Older v3 qualification binding remains available for diagnostics.

The verifier can normalize supported values from the frozen native replay
audit. Missing, sampled, incomplete and below-floor populations are
inconclusive. A signed plan or an observation with a plausible name cannot
supply absent exact telemetry. The archive replay uses development evidence
only. Candidate-wide qualification still requires trusted replay across the
required matrix and all independent release checks.

## Network custody

`release-network-conditions-v1` binds the exact ordered cell network modes
and a separately authenticated lab-conditions digest. It uses the phase
reservation's network value as maximum entitlement. Ordinary TCP requires
private IPv4 loopback; the other current families require `none`.

A dual-signed `release-evidence-acceptance-request-v4` pins the ordered
`release-network-observation-index-v1` in addition to the evidence index.
The resolver checks exact observation bytes for every captured cell, slot and
arm. Real accepted replay also requires an independently provisioned custody
verifier. Observed scope and boot identity must match the captured cell and
reservation, and the namespace and isolation observations must match each
signed arm record. Signature validation establishes endorsement of bytes.
Operational custody and isolation require independent evidence from the lab.

The code supplies no operational verifier or lab credentials. Synthetic
signature and custody controls exercise verification logic only. Calibration,
held-out operation, and G4 adoption require their existing separate approvals.

## Development SMT block replay

`release_successor/smt_block.py` exposes `verified_block` for bounded offline
replay. The caller must independently authenticate the raw SHA-256, exact
controls and ordered placements, and supply its approved policy set. The
explicit `development-open-loop-saturation-v1` scope identifies the intended
measurement population; it is not evidence that saturation was achieved.
The adapter checks the successor deadline and phase lengths and delegates
event validation to the saturated development audit. It returns exact ordered
per-offer records and the audited occupancy observations. The byte and record
caps are implementation bounds, not population floors. The result remains
development-only and grants no custody or qualification authority.

## Scalar SMT payload witness

For fixed-policy scalar-integer successor captures, the runner emits
`scalar_payload_version: 1` and records each accepted task's actual scalar
input and output. Legacy output and other workload schemas do not gain these
fields. Two 64-bit values are retained per event within the existing bounded
trace capacity; lab plans must budget the extra memory and output bytes.

`smt_payload` computes the runner's unsigned recurrence and binds the planned
schedule and payload controls to a digest, excluding the fixed policy contrast.
Its verifier checks every accepted task in a previously verified SMT block.
The emitted values are self-reported, not independent custody or proof of
execution. Seed-only changes do not establish independent effective work;
this projection alone cannot authorize a whole arm or qualification.

## Offline scalar SMT arm assembly

`smt_arm.assemble` takes one independently authenticated native geometry plan,
ordered slot pins, ordered immutable capture bytes, fixed/candidate policy
contrast, and independently authorized per-arm and combined budgets. Each
slot entry in the pins and captures repeats its exact id, coordinate and order;
each arm contains an ordered list of SHA-256 digests or corresponding bytes.
The caller must authenticate phase, cell, slot, arm, and pin provenance and
supply all capture data without relying on capture-supplied names. The
assembler preflights all bytes, record counts, slot coverage and bounds before
replay, then validates each native block and scalar payload witness. It returns
the per-block observations and the measurement-window offered counts per arm
and slot. Counts are not latency samples or qualification populations. Replay
expands one block at a time; per-offer rows are discarded after its audit.
The externally supplied memory estimate is not independently audited here,
and must account for per-block expansion, capture bytes and retained summaries.

This path supports fixed-policy scalar-integer blocks only. The block descriptor
contains fixed-arm controls; the independent contrast supplies the candidate
policy. Class offer counts, placement and phase lengths must match geometry.
The slot reuse check excludes seed-only changes; even a passing check does not
establish independently varied effective inputs, real saturation, custody,
qualification, or release authority. `smt_matrix.assemble` additionally takes
independently authenticated ordered phase/cell identities, per-cell inputs and
budgets, and a combined matrix byte/record budget. It rejects seed-only work
reuse and capture reuse across cells and phases before decoding any block.
The caller remains responsible for authentication, custody and the memory
budget, and a passing matrix is diagnostic rather than qualification evidence.

## Offline memory and shutdown arm assembly

`pressure_arm.assemble` takes one independently authenticated geometry plan,
ordered slot and arm capture pins and bytes, an aggregate byte budget, policy
controls, and pinned frozen pressure audit modules. A block descriptor holds a
successor input trace; both arms replay that same intent. Geometry binds the
cell load, cutoff, offer kinds and CPU placement. The caller authenticates the
case and remaining geometry, each pin and all modules. Capture bytes are bounded
and hashed before any capture is parsed. Identical captures cannot be reused
across arms or slots; repeated blocks in one arm and slot remain distinct.

Each block retains the reconciled native summary and actual populations. Memory
counts audited dispositions by planned offer kind; shutdown counts submitted
rows by audited seal phase and disposition, and counts unsubmitted rows
separately. These actual shutdown classes are observations, not committed
outcome classes. Policy exercise is reported separately. Neither counts nor a
passing replay establish eligibility, independent custody or qualification.
The caller must budget memory for capture snapshots and expanded per-block
replay as well as output summaries. This diagnostic does not launch a workload.

The adapter rejects schedules with any offer at or after the cutoff, including
otherwise valid cropped memory inputs; planned offer counts therefore describe
in-window offers only. Warmup, drain and quiescence geometry are conservative
caller-supplied bounds, not durations verified by this adapter.

`pressure_matrix.assemble` accepts independently authenticated ordered
phase/cell identities and corresponding pressure arm inputs. It checks every
plan, pin and per-cell and matrix byte budget before decoding any capture;
it rejects effective work and raw capture reuse across cells and phases.
Same-slot, same-arm repeated blocks remain ordered and distinct. As with the
single-cell diagnostic, these checks do not establish custody or qualification.


## Mixed native matrix

`native_matrix.assemble` takes one independently authenticated ordered
phase/cell list and the existing per-cell SMT or pressure inputs. It checks
all projected plans, per-cell capture pins and the combined raw-byte and SMT
JSONL-record limits before either family is replayed. Pressure captures are
single JSON documents bounded by bytes. Unsupported families fail closed.
The existing single-family interfaces use the same coordinator and retain
their family restrictions and budget forms. Outputs remain diagnostic; callers
must independently authenticate inputs, budget memory, and establish custody.

## File-backed native block inputs

`native_block_input.load` is a diagnostic staging primitive. It accepts an
independently authenticated ordered matrix, a trusted open directory descriptor,
per-arm index paths and an exact pin map keyed by phase, cell, slot and arm.
The pin must be the authenticated arm SHA-256 for the exact index bytes; an
index-supplied digest cannot authenticate itself. Caller-owned authorization and
custody remain required, and this format does not change frozen v1 roles.

Each `successor-native-arm-block-index-v1` JSON object contains `format`,
`phase`, `cell`, `slot`, `coordinate`, `order`, `arm` and an ordered `blocks`
list. Each block contains its zero-based `ordinal`, relative `path`, and
`sha256`. Every index is checked against its independently pinned scope and
all index metadata is checked before block reads. Cross-arm path or digest
reuse is rejected; repetition within one arm remains ordered. The loader uses
bounded no-follow snapshots and returns per-cell pins and bytes in the existing
native coordinator shape. Its total-byte bound includes index bytes and every
block read. The caller must budget memory for those snapshots and the later
replay expansion; hashes and paths do not grant release authority.

Shutdown successor captures include a `shutdown-rusage-self-v1` run CPU
witness. Its RUSAGE_SELF user and system endpoints are in microseconds (1000 ns
serialization quantum). The first follows runtime setup and precedes origin;
the second follows producer and runtime joins and final trace collection,
before final metrics, reconciliation, cleanup and serialization. Replay checks
endpoint order and recomputes their combined delta. It is process-wide and
does not attribute CPU to individual classes. Memory has no such witness.

## Synthetic signed native metadata

`native_evidence.validate` is a synthetic-only binding prerequisite. It checks
existing dual-signed evidence-acceptance records, exact independently supplied
score-plan role pins and signed ordered plan index, and a distinct
`successor-native-score-plan-v2` envelope containing the native geometry plan,
ordered classes, objective and evidence format. Each signed manifest cell must
carry a `successor-native-cell-contract-v1` extension containing the same
complete plan, classes, objective and evidence format. Canonical exact
comparison covers geometry and every ordered committed block control. The
existing v1 synthetic diagnostic envelope remains supported without a cell
contract; a strict resolver must explicitly require v2. Mixed versions fail.
Its `successor-native-evidence-v1` descriptor carries `phase`, `cell`,
`score_plan_sha256`, `manifest_sha256`, and ordered `attempts`. Each attempt
has `slot_id`, `order`, `descriptor_sha256`, `fixed_index_sha256` and
`candidate_index_sha256`. The descriptor digest is the SHA-256 of canonical
JSON for the exact native slot. Ordered projected block digests and arm order
must match the signed original request. Successful validation returns the
plan and per-arm index pins for the diagnostic file loader.

This path never reinterprets `release-evidence-v3` raw-stream hashes. It does
not integrate with `RoleResolver`, validate original-request operational
authority, establish custody, read files, or permit real-mode use. A future
resolver integration must preserve those independent checks and cannot turn
synthetic results into qualification or release authorization.

## Standalone scan diagnostic

`scan_diagnostic.project` bounds a frozen scan ledger and projects its actual
source recipe and ordered offsets and offer times. Equivalent seed values whose
unused high bits change do not establish distinct work. `scan_diagnostic.inspect`
audits bounded, pinned capture bytes through the frozen native scan reconciler,
including its fixed/observe policy, cache, placement and resource checks.

The default producer output omits the input witness. The optional
`--input-witness` records parsed window, seed, sizes and ordered offer rows.
`inspect_witnessed` checks those fields against an independently pinned
ledger. This verifies reported parser input only; it does not establish
execution identity, custody, runtime phases, qualification or release
authorization. The diagnostic remains outside matrix and signed resolution.

## Opt-in scan whole-arm and mixed matrix diagnostic

`scan_arm.assemble` audits ordered fixed and candidate scan captures using
committed scan plans, independently pinned canonical JSON ledgers and pinned
capture bytes. It verifies producer-parsed input witnesses and the frozen
fixed/observe policy checks. `scan_matrix.assemble` combines scan, saturated
SMT and pressure diagnostics; it checks the entire matrix's ordered geometry,
effective-work uniqueness, pins and byte bounds before decoding captures.
Scan cells extend the pressure-shaped matrix cell with `ledger_pins`: an
ordered slot list containing `id`, `coordinate`, `order`, and `blocks`, where
each block pin hashes the canonical ASCII JSON rendering of its committed
trace (sorted keys, compact separators, non-finite numbers rejected).

These are opt-in diagnostics. The existing native matrix and signed evidence
resolver do not accept scan through this path. Witnesses report producer-parsed
inputs; they do not prove execution identity, independent custody, runtime
phases, qualification or release authorization.

## Synthetic signed scan snapshots

The synthetic native resolver accepts scan cells only with an explicitly
trusted frozen scan ledger validator and an independent `scan_ledger_pins` map.
Each scan cell maps to the ordered `scan_arm` ledger-pin slots; the pins cover
the canonical committed trace bytes, independently of the signed plan and
arm-index pins. The signed plan must use native score-plan v2. Mixed scan and
existing native cells retain matrix-wide effective-work checks, and all index
metadata is checked before any block payload read. Metadata and block reads
share the resolver's bounded budget.

The resolver returns immutable pinned snapshots, not replay or authorization.
The caller can pass those snapshots, independently authenticated plans, ledger
pins and policy controls into `scan_matrix.assemble` for a diagnostic audit.
The scan producer witness reports parsed input; independent process identity,
phase timing and custody checks remain necessary for any real acceptance.

## TCP parsed-input witness diagnostic

The native I/O producer accepts `--input-witness` for TCP and FILE. The TCP
witness records the parsed window, full seed and ordered offer IDs, times and
deadlines, together with the versioned 257-byte frame recipe. The recipe and
parsed seed and ID determine the generated frame bytes. The FILE witness uses
the affine binary32 source recipe, including the native operation deadlines.
The default producer output omits these witness fields.

`tcp_input_witness.inspect` checks independently pinned ledger and capture
bytes, strict witness equality, geometry bounds and the frozen TCP accounting
and backend audit. A multishot fallback is reported as such. The result records
producer-reported parser input only; it does not establish process identity,
namespace isolation, independent custody or release qualification.

## Synthetic signed FILE and cancellation snapshots

The synthetic resolver accepts FILE and cancellation cells only with their
independently trusted frozen adapters, ordered canonical ledger pins and an
independent per-cell controls and contrast binding. Every signed v2 block must
use the same CPU and family contrast, and the independent binding must match.
Mixed plans retain matrix-wide effective-work checks, and index metadata is
validated before block payload reads under the shared resolver byte budget.

`native_file_cancel_binding.assemble` checks those independent bindings again
before passing immutable snapshots to the paired family audit. These diagnostics
do not establish execution identity, independent custody, phase timing or
release qualification.

## Synthetic native payload streaming

The synthetic resolver's optional trusted `stream_sink` receives one immutable,
pin-verified payload at a time, in plan, slot, arm and ordinal order, after all
index metadata has passed. The sink must release payload references before it
returns, keep side effects rollback-safe and withhold results until the resolver
returns its distinct successful stream result. A late read or sink failure raises
instead; previously delivered callbacks are the sink's rollback responsibility.
Index metadata remains resident, so this bounds payload residency only.

The resolver reserves the loader's byte allowance before running callbacks
outside its lock. Failed streams retain the reservation. This diagnostic route
does not establish custody, release eligibility or operational authority.

## Synthetic pre-acquisition capacity gate

The synthetic resolver optionally accepts `capacity_gate` with an independently
trusted frozen scorer, exact per-cell frozen plan bytes and independent pins,
and per-plan and cumulative byte bounds. After signed native metadata is
validated and before any arm index or payload read, the gate validates each
frozen plan, matches its cell, fixture and classes to the signed native plan,
derives the verifier-owned metric registry entries, and checks whether each
arm's scheduled geometry can possibly reach their floors. Caller-selected
requirements are not accepted. The result is a necessary bound only; observed
sample counts, execution identity, custody and qualification remain separate.

The gate supports scan, chase (including the affine-chase cases), mixed,
FILE, ordinary TCP, cancellation, memory and shutdown. Memory bounds each
frozen class by the authenticated offer's ordinal and action. Shutdown uses
the full scheduled work count as a conservative upper bound for each phase
and allows at most one lifecycle observation per block. Scalar SMT lacks a
verified frozen whole-arm population mapping and is rejected by this gate.

## FILE retained-byte diagnostic

The FILE producer's optional `--retention-witness` includes the input witness
and bracketed samples of its root account. An in-window atomic sample at
the configured 8,192-byte ceiling proves the exact run-scoped peak. A lower
sample or one whose bracket crosses the cutoff leaves the peak unavailable.
With `retention=True`, the paired FILE audit reports a run-scoped peak for a
slot and arm only when every promised block has exact evidence. The signed
FILE snapshot adapter exposes the same check as `file_retention=True`.

## Memory retained-byte diagnostic

The single-block memory audit binds the successor wire and capture to
independent pins and replays the native root-account lease transitions. An
accepted demand that reaches the 3,145,728-byte root cap and finishes before
the cutoff proves that run's exact peak; lower or cutoff-ambiguous evidence
remains unavailable. This does not establish a class peak or score an arm.

The paired pressure audit accepts `retention=True` and independently pinned
ordered memory input wires via `ledger_pins`. It reports a separate peak for
each slot and arm only when every promised block has a distinct capture and
an exact single-block result. The ordinary output remains unchanged unless
this diagnostic is requested. Neither form confers qualification authority.

## Mixed SMT development witness

The optional `successor-mixed-v1` producer mode records the actual 16 KiB
per-core pointer-chase cycle and accepted scalar/chain task inputs and outputs.
A trusted planning process must independently commit each canonical cycle,
starting at vertex zero, in the signed mixed block before replay; seed equality
is not a cycle commitment. The synthetic signed adapter checks both fixed
policy captures against that same committed graph and rejects missing, reused
or contradictory evidence. The graph can be obtained from an independently
observed planning run of the exact executable, subject to caller provenance.
This mixed workload is scalar plus pointer chase, not proof of vector
instructions, scheduler eligibility, continuous residency or qualification.

## SMT payload thread linkage

The optional `successor-mixed-tid-v1` producer mode records Linux PID and
TID values at payload execution endpoints. It uses `CLOCK_MONOTONIC` directly
for both payload timestamps and the measurement window, rather than assuming
a relationship to the default C++ steady clock. The pinned mixed-block reader
checks the version, clock, process identity, thread identity, timing and task
coverage. PID/TID and clock values are relative to the producer's namespaces.
External switch evidence needs an independently authenticated common PID and
time namespace or an exact mapping. This linkage does not prove continuous
CPU residency or confer qualification authority.

## SMT scheduler-current residency join

The offline residency join binds a pinned mixed payload/thread capture to a
pinned, independently supplied switch-closure artifact. A separately pinned
common-namespace assertion ties both sources to the exact run, boot, slot,
arm, measurement window, task lifetimes and permitted CPUs. The caller must
independently authenticate that assertion, the namespace identities and the
recorder's complete, unfiltered, loss-free coverage; hashes alone do not do so.

For each in-window payload the join intersects half-open scheduler-current
intervals on its reported CPU. A gap or preemption prevents complete coverage,
and unexpected CPU placement fails the audit. An empty population is unavailable.
Scheduler-current time does not establish execution through interrupts,
eligibility, custody or release qualification.
