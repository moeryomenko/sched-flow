# Release evidence successor contract v3

This is the implementation contract for R01–R03, not an authorization to
run a benchmark or adopt a release gate. It extends the frozen v2 procedure in
[release-preflight.md](release-preflight.md), [release-manifest.json](release-manifest.json),
[paired scoring](paired-score/README.md), [whole-arm descriptors](paired-score/whole-arms.md),
and [synthetic custody](cohort-handoff/README.md). Those documents remain
normative for their existing gates. Missing evidence remains missing, not zero.
R01–R03 are offline software; G4 adoption, real custody, lab access and any
real dispatch each need separate decisions. The v2 manifest and preflight must
remain byte-identical. A v3 manifest is a separate file and must pin the exact
v2 manifest bytes; it cannot change v2 thresholds, order, or required gates.

## Common encoding and trust

All v3 JSON is UTF-8, strict JSON with duplicate and unknown members rejected,
no non-finite numbers, integers in stated units and lowercase 64-hex SHA-256.
Files are hashed as exact bytes. Canonical object commitments use the ASCII
JSON algorithm in whole-arms.md; arrays preserve order. IDs are nonempty ASCII
`[a-z0-9][a-z0-9-]{0,127}`. Existing v1 `case` and `load` strings are
exempt from this ID grammar and retain their exact validated v1 values. A path is relative to its containing index, with
no absolute paths, `..`, symlinks or non-regular files; readers open beneath
an already trusted directory, verify bytes and reject replacement during read.
These paths are locators, not authority. Records below have exactly the named
members; nullable fields are explicitly identified. No input-supplied key,
identity, digest, clock, reservation, or boolean can establish its own trust.

The independently provisioned trust configuration contains `format` =
`release-trust-v3`, `mode` (`synthetic` or `real`), `store_id`,
`owner_key_id`, `owner_public_key`, `custodian_key_id`,
`custodian_public_key`, `candidate_revision`, `candidate_tree`,
`v2_manifest_sha256`, `v2_preflight_sha256`, `phase`,
`phase_manifest_sha256`, `build_receipt_sha256`, and
`reservation_sha256`. Git IDs are full lowercase 40- or 64-hex IDs. Key
IDs are SHA-256 of raw 32-byte Ed25519 public keys; public keys are lowercase
hex. Trust configuration and its expected hash are delivered through an
independent authenticated channel, outside the bundle. Real keys must be
separately controlled, distinct and provisioned by their respective parties;
synthetic keys are test-only and cannot be accepted by a real dispatcher.
Key enrollment, revocation, secure clock and the identity of the trusted
custodian host are external operational decisions, not inferred from a hash.

A decision envelope has `format` = `release-decision-v3`, `role` (`owner`
or `custodian`), `key_id`, `payload`, and `signature` (128 lowercase hex
characters, Ed25519 over canonical ASCII JSON of the payload). Payload has
exactly `format` = `release-decision-payload-v3`, `decision_id`, `role`,
`action`, `phase`, `request_sha256`, `store_id`, `not_before_ns`, and
`expires_ns`; times are Unix epoch nanoseconds, start inclusive and end
exclusive. An authenticated decision requires the matching independent key,
valid signature, matching role, request, store and phase, current trusted
clock, and `action` = `allow`; expiry, revocation, malformed or conflicting
records fail closed. Owner and custodian sign independently; one signature
cannot stand for both. Decisions must be reissued for a changed request or
resume. Hashes prove binding, not permission or truth of observations.

## R01: evidence and scoring handoff

The final held-out manifest has `format` = `release-manifest-v3`, `v2_manifest_sha256`,
`candidate_revision`, `candidate_tree`, `methodology_sha256`, `spec_sha256`,
`quality`, and `cells`. `quality` is exactly the v2 quality object. Each cell
has `family`, `case`, `load`, `geometry`, `controls`, `classes`, `objective`,
`score_plan_sha256`, `qualification_sha256`, and `evidence_schema`. Cells
are ordered and uniquely keyed by `(family, case, load)` and cover every
required case and load of all nine v2 families: scan, chase, mixed-ts-ves,
saturated-smt, file, ordinary-tcp, cancel, memory and shutdown. Geometry,
controls, classes and objective are the exact corresponding preregistered
score-plan values; `qualification_sha256` pins the separate approved design
and observation requirements, not a result. `evidence_schema` is
`release-evidence-v3`. Missing geometry, classes, operating points or a
required family makes the matrix inconclusive; in particular, the current
saturated-SMT development trial does not supply release geometry.

A `release-evidence-v3` descriptor has `format`, `family`, `case`, `load`,
`phase` (`calibration` or `held-out`), `score_plan_sha256`,
`receipts_sha256`, `qualification_sha256`, `build_receipt_sha256`,
`manifest_sha256`, `artifact_scope`, `capture_scope`, and `attempts`.
For calibration, `manifest_sha256` pins the provisional calibration manifest
and `qualification_sha256` is null; for held-out it pins the final manifest
and qualification is mandatory.
`artifact_scope` contains `revision`, `tree`, `binaries` (object mapping each
role to its exact file SHA-256), and `dependencies` (object mapping each
resolved library role to its exact file SHA-256). `capture_scope` contains
`host_id`, `boot_id`, `cgroup_id`, `cpus` (sorted unique integer array),
`memory_max_bytes`, `memory_swap_max_bytes`, `scratch_max_bytes`, and
`network` (`private-netns-ipv4-loopback` where TCP applies, otherwise
`none`). All must match the authenticated reservation and build receipt;
identifiers alone do not attest isolation. An attempt has `slot_id`, `order`,
`descriptor_sha256`, `fixed_sha256`, and `candidate_sha256`. The arm hashes
are exact raw stream hashes, or null only for missing captures. Each descriptor
pins the existing whole-arm descriptor, including ordered ledgers and effective
work; score plan and receipts retain their v1 schemas and semantics. R01
re-audits raw captures via the applicable native validator, verifies all
bindings and effective work across the entire matrix, and scores each cell
using the existing scorer rules. Synthetic captures are explicitly identified
and can test logic only. Do not infer native metrics from synthetic captures,
summary fields, or unavailable telemetry. Distinct effective work, fresh
processes, non-overlap, verified placement and independent qualified repeats
are required; uniqueness of hashes alone does not establish independence.

The evidence index has `format` = `release-evidence-index-v3`,
`manifest_sha256`, and `entries`: an ordered array of `{path, sha256}` for
one descriptor per manifest cell. The scorer output has `format` =
`release-score-v3`, `manifest_sha256`, `evidence_index_sha256`, `cells`
(array of `{family, case, load, status, report_sha256, reasons}`), and
`status` (`pass`, `fail`, or `inconclusive`). A validated hard failure in
any matched arm fails even if the pair is unusable; otherwise all required
cells must pass for matrix pass. Missing, unsupported, mismatched, uncertain,
or insufficient evidence is inconclusive, never silently dropped. The scorer
returns 0/1/2/3 for pass/fail/malformed/inconclusive respectively. Reports
must retain all attempts, reasons and v1 measurement and reserve decisions.
Calibration has six pairs; held-out has sixteen primary pairs and two reserves,
one per order. The existing same-order quality-only replacement rule applies.
Actual per-arm and class populations meet the v2 p99, p99.99 and p99.999
floors; no pooling to reach a floor. Every v2 numeric, correctness, effect,
retirement, drain, progress and guardrail rule remains in force.


### Calibration manifest and phase binding

Before calibration freeze a separate `release-calibration-manifest-v3` object
with exactly `format`, `v2_manifest_sha256`, `candidate_revision`,
`candidate_tree`, `methodology_sha256`, `spec_sha256`, `quality`, and `cells`.
Each provisional cell has exactly `family`, `case`, `load`, `geometry`,
`controls`, `classes`, `objective`, `score_plan_sha256`, and `evidence_schema`,
with the same meanings and v2 gates as a final cell. It contains no final
manifest or qualification hash. It binds the same candidate and artifact build
receipt as the later final manifest, but calibration settings and plans may be
provisional. A calibration request, phase trust configuration, reservation,
evidence descriptor, evidence index and score report bind this provisional
manifest in their respective `manifest_sha256` or `phase_manifest_sha256`
field. The calibration evidence descriptor's `qualification_sha256` is null.
The role map's `phase-manifest` resolves this file for calibration and the
final `release-manifest-v3` file for held-out. Calibration has no final
qualification roles or held-out inputs. A final qualification pins both the
completed calibration report and provisional manifest; the final manifest
then pins that qualification and held-out plan. Thus the dependency order is
provisional manifest, calibration request and evidence, calibration report,
final qualification, final manifest, held-out request and evidence. No object
in that chain references a later object. Phase trust pins are separately
authenticated and phase-bound; a calibration pin cannot authorize held-out.
The reservation schema's manifest field likewise refers to the selected phase
manifest. These software contracts do not approve lab adoption or dispatch.

### Build receipt resolution

`build-receipt` is the exact v2 `freeze-receipt` JSON, independently pinned
by `build_receipt_sha256`. Its top-level fields are `revision`, `tree`,
`manifest_sha256`, and `files`; each file entry has `path` and `sha256`.
Its manifest pin is the v2 manifest, not either phase manifest. Apply the
existing `validate_freeze` checks in `release_preflight.py`, including exact
required file roles, Git identity, static artifact and dependency validation,
and rehash after inspection. The `files` binary role names map directly to
`artifact_scope.binaries` keys, and the required library role names map
directly to `artifact_scope.dependencies` keys; values must equal the receipt
digests. The remaining receipt entries are provenance inputs, including
`frozen-spec`, whose digest equals the independently resolved `spec` role.
Unlike role-map paths, v2 receipt paths are absolute and retain the existing
v2 validation rules; they are used only inside the trusted inspection host,
not interpreted as bundle-relative paths or supplied as authority by capture.
The receipt is independently pinned and its claims are checked against the
actual files; static consistency does not authenticate execution.

## R02: custody and the real boundary

The offline authority request has `format` = `release-request-v3`, `phase`,
`store_id`, `manifest_sha256`, `build_receipt_sha256`, `reservation_sha256`,
`cohort_commitment_sha256`, `score_plan_sha256`, `evidence_index_sha256`
(null before capture), and `attempts`. Each attempt has `family`, `case`, `load`, `slot_id`, `order`,
`descriptor_sha256`, `effective_block_sha256` (ordered array), and `arms`
(the two labels in execution order). For each cell, attempts exactly match its score plan primary slots followed
by reserves, in declared order, and cells follow phase-manifest order. The
full `(family, case, load, slot_id)` tuple is unique; slot IDs may repeat
across cells. All attempts, including reserves, are frozen before claim; commitments bind exact descriptors and effective blocks
without exposing held-out input. Reservation bytes bind candidate, artifact
and cgroup scope, host, exclusive time interval and lab conditions. Independently
pinned receipts and reservation are verified against actual bytes; trusted
owner and custodian decisions authorize this exact request, phase and store.
Offline readiness reports validate these records and return `ready`, `blocked`
or `invalid` with reasons, but cannot open inputs or execute a command.

Calibration may be authorized and run before the final qualification and
held-out freeze, using separate calibration inputs and decisions. It must not
read, open, derive or dispatch held-out inputs. Freeze operating points, full
manifest, qualification, plans and fresh held-out commitments after calibration
and before held-out access; retuning invalidates that freeze and needs fresh
held-out inputs. Held-out readiness fails closed until qualification, both
authenticated decisions, independent pins and reservation all match. Synthetic
readiness and mock store state are never real authority.

A future separately approved real dispatcher receives one phase-bound request,
independent trust configuration and both decisions; it must not accept a
synthetic mode or key. It checks them immediately before each arm, verifies
actual artifact bytes, process/cgroup scope and reservation, and only then
opens the selected input and launches the pinned executable in the designated
scope. No shell command from a bundle is executable. Inputs for both arms are
identical and the actual effective contrast is audited. Captures are bound to
slot, arm, scope, process and request and published only after capture and
teardown are confirmed. The dispatcher is outside R02 and R03; no offline
readiness result or mock handoff can cross that boundary.

The designated private durable store atomically claims the complete request
and reserves every slot and effective-block digest, including unused reserves,
with uniqueness across phases and requests. Before each arm can cross the
boundary, commit and sync a `started` record with request, phase, slot, arm,
sequence and input commitment; a crash after that point spends the entire
attempt, even if execution is uncertain. After a confirmed capture and
teardown, atomically persist its exact hash and final state. A matched pair
may use only a preregistered same-order reserve for the v2 capture-quality
conditions; an interrupted or uncertain attempt is never replayed and is not
itself evidence of eligible quality failure. Recovery first fences any prior
process and resources, verifies the same store and journal without rollback,
and obtains fresh owner and custodian decisions for a recovery request naming
the spent attempt and proposed next action. Missing, copied, restored, corrupt
or uncertain store state blocks operation pending an external custody decision;
there is no reset or automatic replay. Store transactions and durable sync
must survive interruption at every boundary, and concurrent claimers cannot
both succeed. Recovery cannot bypass the scorer's reserve eligibility rules.

## R03: standalone offline successor

R03 consumes the selected phase manifest, independent trust configuration
and pins, decisions, phase-appropriate qualification, and private store snapshot.
Post-capture mode additionally consumes the evidence index and raw evidence. It performs static checks and invokes R01/R02 offline interfaces;
it never runs workloads, opens sealed inputs, executes artifact bytes, changes
host resources, issues decisions or starts a dispatcher. It verifies the v2
manifest and preflight byte identities against independent pins, all v3 links,
and the nine-family matrix. It emits `release-readiness-v3` with `format`,
`manifest_sha256`, `phase`, `authority_status`, `score_status`, `status`
(`ready`, `blocked`, `invalid`), `scope` (`pre-capture` or `post-capture`),
and `reasons` (array). `ready` means only
that supplied offline prerequisites passed; it is not release approval or
permission to dispatch. Missing held-out evidence cannot produce a score pass.
The handoff between R01, R02 and R03 is the exact versioned records above;
implementations reject schema substitution and retain v1 scorer semantics.

## Normative handoff clarification

This section fixes the input and lifecycle details for implementations of the
schemas above. Every digest named below resolves to bytes by the role map;
no consumer may treat an unresolved digest as evidence. The role map is a
`release-inputs-v3` JSON object with exactly `format` and `objects`. `objects`
is an array of `{role, sha256, path}`; each role is unique, each path obeys
the common path rules relative to the role map's directory, and each digest
is verified against the exact opened bytes. Required singleton roles are
`v2-manifest`, `v2-preflight`, `phase-manifest`, `methodology`, `spec`,
`build-receipt`, `reservation`,
`request`, `owner-decision`, and `custodian-decision`. Cell roles are `score-plan/<family>/<case>/<load>` and, for held-out,
`qualification/<family>/<case>/<load>`;
post-capture roles add `matrix-score`, `evidence-index`, `evidence/<family>/<case>/<load>`,
`receipts/<family>/<case>/<load>`, and `score-report/<family>/<case>/<load>`.
For each cell role, encode each UTF-8 component as lowercase hex of its exact
bytes, with no normalization or alternative encoding; `/` separates encoded components. This is reversible and preserves v1
case and load values, including embedded slashes. The
corresponding manifest, request, descriptor or index digest must equal the
role-map digest. Every referenced score-plan descriptor, ledger and raw
capture is resolved according to its existing v1 interface and independently
verified; role-map paths are locators only. Trust configuration is supplied
outside this map, with its expected digest independently authenticated as
specified above. Missing, duplicate, extra conflicting or unresolvable roles
are invalid; optional post-capture roles are absent before capture. The map
itself is transport, not a root of trust. `methodology` resolves the exact
[methodology](release-methodology.md) bytes pinned by `methodology_sha256`, and `spec` resolves the exact
frozen specification bytes pinned by `spec_sha256`. `matrix-score` resolves
the complete `release-score-v3` report, not a cell report. Its cell
`report_sha256` values resolve through the corresponding `score-report` roles.
The role map is never self-hashed. Independent pins and signed requests bind
the root objects; each child digest resolves through its role or the existing
v1 score-plan and receipts paths, and no digest is accepted solely from the
same untrusted bundle.

A qualification is a separate `release-qualification-v3` JSON object with
exactly `format`, `family`, `case`, `load`, `geometry`, `controls`, `classes`,
`objective`, `required_metrics`, `observation_rules`, `independence_rules`,
`calibration_evidence_sha256`, and `calibration_manifest_sha256`. The family through objective
values exactly equal the manifest cell. `required_metrics` is a nonempty sorted
unique array of metric IDs required by the frozen v2 rules and this cell;
`observation_rules` maps each ID to `{scope, source, minimum_count}`, where
scope is `class` or `run`, source is an explicitly named native raw field or
validator output, and minimum count is a nonnegative integer. It cannot turn
an unobserved, sampled or lower-bound measurement into an exact observation.
`independence_rules` is `{fresh_process: true, nonoverlap: true,
distinct_effective_work: true, same_host_boot: true}`. The calibration evidence digest pins the exact calibration report bytes;
`calibration_manifest_sha256` pins its provisional manifest.
The owner and custodian separately authenticate the qualification request.
Those decisions use the decision envelope above with `phase` = `qualification`
and `action` = `allow`; the request is a `release-qualification-request-v3`
object with exactly `format`, `qualification_sha256`, `candidate_revision`,
`candidate_tree`, and `store_id`. The qualification contains no request or decision backreference; the
authenticated request binds its exact digest. The
role map adds `qualification-request/<family>/<case>/<load>`,
`qualification-owner-decision/<family>/<case>/<load>`, and
`qualification-custodian-decision/<family>/<case>/<load>` and resolves each
request and decision. The role `calibration-report/<family>/<case>/<load>` resolves the exact
`release-score-v3` report for the provisional manifest, and
`calibration-manifest/<family>/<case>/<load>` resolves its provisional
manifest. Their hashes equal the qualification calibration fields, and the
report must contain the matching cell and calibration evidence index digest.
A qualification does not itself prove the stated
properties: the independent decision and actual audited evidence are both
required. Calibration qualification may be provisional and is not sufficient
for held-out readiness.

The final held-out manifest is frozen after calibration and contains qualification and score
plan digests, but no receipt or outcome digests. Score plans and qualification
records do not contain the v3 manifest digest; build identity inside existing
whole-arm descriptors remains the independently pinned build manifest, not
the v3 release manifest. The request pins the completed v3 manifest and score
plan and is signed after freeze. The resulting evidence descriptors pin the
manifest, plan, qualification, build receipt and receipts only after capture;
the evidence index pins descriptors and the score report pins the index. No
object hashes itself or an object that depends on its own hash. The
`evidence_index_sha256` in a pre-capture request is null and stays null; a
post-capture evidence index is independently pinned by a new authenticated
`release-evidence-acceptance-request-v3` with exactly `format`,
`request_sha256`, `evidence_index_sha256`, and `store_id`, plus distinct
owner and custodian decision envelopes with `phase` = `evidence-acceptance`.
The map adds `evidence-acceptance-request`, `evidence-owner-decision`, and
`evidence-custodian-decision` in post-capture mode. Capture-supplied host,
cgroup, artifact and reservation claims are observations to cross-check
against independent trust, authenticated reservation and trusted custody
records; they cannot establish operational truth on their own.

The reservation is `release-reservation-v3` with exactly `format`, `id`,
`candidate_revision`, `candidate_tree`, `manifest_sha256`, `host_id`,
`cgroup_id`, `cpus`, `memory_max_bytes`, `memory_swap_max_bytes`,
`scratch_max_bytes`, `network`, `not_before_ns`, `expires_ns`, and
`conditions_sha256`. Scope and time fields have the meanings above;
`conditions_sha256` pins an independently supplied owner/custodian-approved
lab conditions document, resolved by role `reservation-conditions`. The
reservation is independently pinned in the trust configuration and signed
indirectly by both decisions on the request. The cohort commitment is a
`release-cohort-v3` object with exactly `format`, `phase`, `cohort_id`, and
`attempts`; its attempts equal the request attempts byte-for-byte after
canonicalization and expose commitments only, not sealed input. Role `cohort`
resolves it and its hash equals `cohort_commitment_sha256`. Existing mock
reservation and cohort schemas are synthetic test inputs only; they cannot
substitute for these real authority records. The manifest does not pin the
reservation, so the reservation can bind the already frozen manifest without
a cycle. The release request's `score_plan_sha256` pins a canonical JSON
array of `{family, case, load, sha256}` in manifest order, stored as role
`score-plan-index`; each digest equals its manifest cell and role-map entry.

R03 requires exactly one `--phase calibration|held-out` and exactly one
`--scope pre-capture|post-capture`; other combinations or repeated options are
invalid. `pre-capture` checks the selected phase manifest, all plans,
held-out qualifications when applicable, independent pins, reservation, cohort commitments, both
decisions and store readiness; it requires no receipts, evidence index,
score report or held-out outcome. Its `score_status` is `not-run` and `ready`
means only offline prerequisites are met. `post-capture` additionally checks
the authenticated evidence acceptance, complete index, raw evidence, store
records and R01 reports; `score_status` is `pass`, `fail` or `inconclusive`.
A missing required post-capture input is blocked, never a pass. Neither mode
grants operational permission. R02 implements offline authorization checking,
a durable one-use claim and start/finish transaction model, and boundary tests
using synthetic invocations. These tests must exercise concurrent claims,
crash at each durable transition, replay, stale store and phase mismatch.
No R02 implementation opens real held-out inputs or launches a real process;
that boundary requires separate operational approval and a separately approved
real dispatcher. Synthetic transactions must use an isolated synthetic store
and cannot be promoted or interpreted as real claims or permissions.

The successor pressure replay accepts an optional version 1 `contrast` request
with `arm` (`fixed` or `candidate`) and independently committed native policy
controls (`policy_evidence_version`, CPU, and, for shutdown, caller affinity).
It audits the pinned raw capture with the frozen native policy inspector: memory
binds fixed to `discard-on-return` and candidate to `keep-pages`; shutdown binds
fixed to `park-quiescence` and candidate to `poll-quiescence`. The returned
`policy_contrast` reports effective settings, resource limits, and whether the
policy was exercised. A false `exercised` value is not qualification evidence.
The caller must authenticate the arm, controls, frozen inspector, and raw digest;
this check does not establish custody, independent observations, or qualification.
Omitting `contrast` preserves the earlier diagnostic replay behavior.
