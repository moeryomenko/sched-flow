# Synthetic paired replay custody

This non-installed tool exercises the paired replay protocol with opaque
synthetic input commitments. It opens no cohort input, launches no programs
and takes no measurements. Use Linux with CPython 3.10+ and its standard
library.

## Custodian decision

Before any real run or resume, the release owner and custodian must
independently authenticate the clean frozen candidate, both arm binaries,
manifest, fresh cohort and reservation, confirm the approved lab conditions
and decide whether the precise handoff may proceed. The custodian designates
and controls one private store. The pins file represents expected values for
comparison. Matching it, initializing a store or completing a mock does not
give anyone permission to open a cohort or use lab resources. The tool has
no release mode.

Use the same store for every process and invocation directory. Its identity
pin rejects an accidental switch to another initialized store. Use an
owner-controlled path and a local filesystem with working SQLite locking,
`flock` and durable sync. Processes sharing the custodian UID are trusted.
Keep the database and any journal together; do not copy it to a second
active store, restore stale state, reset claims or edit the store. A copy
contains the same identity and cannot be distinguished by the tool. A missing
or uncertain store is an external custody decision, never permission to
replay. There is no reset or export command.

## CLI and offline inputs

Create an empty `0700` directory to designate as the mock store. Use absolute
paths for the store and bundle, and an absolute pins-file path. The store,
bundle and pins parent must be owned by the caller and mode `0700`; each
input must be a caller-owned regular `0600` file, at most 1 MiB. Keep
ancestors stable and under trusted control. Do not pass cohort IDs or input
content on the command line.

```sh
python3 -B benchmarks/cohort-handoff/handoff.py init-mock --store "$store"
python3 -B benchmarks/cohort-handoff/handoff.py run-mock \
  --store "$store" --bundle "$bundle" --pins "$pins"
python3 -B benchmarks/cohort-handoff/handoff.py resume-mock \
  --store "$store" --bundle "$bundle" --pins "$pins"
```

In the custodian's private environment, read the identity with
`SELECT store_id FROM custody_store` in `claims.sqlite3`. Populate these
strict JSON records (all listed keys are required, no extra or duplicate
keys):

| Record | Fields |
|---|---|
| Separate pins file | `store_id`, `plan_sha256` (exact bytes of `plan.json`), `binding` (expected values below) |
| Bundle `plan.json` | `schema` (`"cohort-handoff-mock-v1"`), `binding`, `groups` (ordered array) |
| Binding | `candidate_revision` (40- or 64-digit lowercase hex), `cohort_id`, `cohort_sha256`, `reservation_id`, `fixed_binary_sha256`, `candidate_binary_sha256`, `manifest_sha256`, `reservation_sha256` |
| Group | `case_id`, `load_id`, `match_sha256` (pin of the common resources and invariants), `pairs` (ordered array, at least five) |
| Pair | `primary` (input pin), `reserves` (finite ordered array of input pins; `[]` for none) |
| Input pin | `input_id`, `input_sha256` (opaque commitment to that input, shared by both arms) |

Identifiers in the plan start with `mock-` and contain only lowercase ASCII
letters, digits and hyphens. SHA-256 values are lowercase hex. Compute
`cohort_sha256` from the UTF-8 bytes of
`json.dumps(groups, sort_keys=True, separators=(",", ":"))`. Matching
resources, case and load are defined once per group. The bundle contains
`fixed_binary.mock`, `candidate_binary.mock`, `manifest.mock` and
`reservation.mock`; these stand-in files are only hashed as opaque bytes.
The mock neither verifies a real build or reservation nor reads any input
bytes corresponding to `input_sha256`.

Exit `0` means initialization or a complete mock. Exit `2` means refused,
interrupted, unavailable or exhausted. Diagnostics have no private details;
stdout is empty except when asking for help. Initializing twice is refused.
Optional mock arguments are mutually exclusive: `--mock-invalid-all`,
`--mock-invalid-at N` and `--mock-pause-at N`. `N` is the one-based arm
invocation number in this process. A pause occurs after recording dispatch,
so a test can terminate the process at a known boundary. The following
examples provision their own synthetic fixtures and exercise the actual CLI:

```sh
# Successful full replay and duplicate attempt from another directory.
PYTHONPATH=benchmarks python3 -B -m unittest \
  test_cohort_handoff.CohortHandoffTests.test_completed_pairs_are_ordered_and_duplicate_cannot_open_from_other_cwd
# SIGKILL after the first arm, reject a retry, then resume with a fresh reserve.
PYTHONPATH=benchmarks python3 -B -m unittest \
  test_cohort_handoff.CohortHandoffTests.test_killed_mid_pair_never_replays_even_after_restart
```

## Private consumption record v1

Use read-only SQLite access within custody. The database is the private
handoff record, never a public benchmark result. Use one read transaction
when inspecting several tables as an active run may make more commits.

| Table | What a consumer reads |
|---|---|
| `custody_store` | The single `store_id` that the pins must name |
| `claims` | `plan_sha256`, `cohort_id`, `cohort_sha256`, exact `plan_json`, and `status` (`active`, `complete`, `exhausted`) |
| `attempts` | Join on `plan_sha256`; `group_index`, `pair_index`, `attempt_index` (all zero-based, primary is zero), `input_id`, `input_sha256`, `status` (`unstarted`, `started`, `valid`, `invalid`, `interrupted`) |
| `arms` | Join on `input_id`; order by `sequence`; `arm` is `fixed` or `candidate`, and `status` is `started`, `valid`, `invalid` or `interrupted` |

The store claims the whole plan atomically and reserves all its input IDs
and hashes, including unstarted reserves. Within each case/load the first
pair starts with `fixed`, the second with `candidate`, and so on. The arms
of an attempt use exactly the same input and matching constraints. An
ordinary mock invalidity records both arms and makes the pair invalid. Only
the next predeclared reserve for that pair can replace it, in the same arm
order. Exhaustion stops the claim; later attempts remain `unstarted`.

Before each arm is invoked, `started` is durable. A stopped process can
leave that status behind: it means the arm may have run. Only explicit
resume with the same pins can reclassify unresolved arms and their started
pairs as `interrupted`, retaining any finished arm. The remainder of an
interrupted pair is skipped, including when its first arm finished but the
second was never started. Resume uses a fresh reserve or records exhaustion.
Completed and exhausted claims cannot resume. Valid means only that the
mock reported success; it says nothing about workload correctness,
qualification or a release gate.

For later integration, the internal `Invocation` marks the trusted adapter
boundary: the validated binding and plan digest, case/load and matched
resource pin, exact input selected by attempt index, and one arm label. A
real adapter would require the custodian decision above, verify that the
same pinned bytes and conditions are actually used, start a fresh process
for each arm and return definitive outcomes only after capture and teardown
are confirmed. Uncertain execution must keep its spent-input disposition;
the real custodian must confirm that the previous process and its resources
are safe before a reserve is used. The mock dispatches in process and has no
child to drain. Do not connect this mock to a replay command line.

## Synthetic whole-arm dispatch

`dispatch-fake` connects custody to the existing [whole-arm
scorer](../paired-score/whole-arms.md) using an in-process model. Use a
fresh synthetic bundle and an independently prepared synthetic owner
authorization. There is no authorization-issuing or release command.
The model does not execute binaries, run commands, open sealed inputs or
collect measurements.

```sh
python3 -B benchmarks/cohort-handoff/handoff.py init-mock --store "$store"
python3 -B benchmarks/cohort-handoff/handoff.py dispatch-fake \
  --store "$store" --bundle "$bundle" --authorization "$owner/authorization.json" \
  > "$receipts"
python3 -B benchmarks/paired-score/score.py "$bundle/score-plan.json" "$receipts" \
  --plan-sha256 "$owner_score_plan_sha256"
```

Initialization is needed only for a new store. Use the same private
filesystem and permissions described above. All input files are capped at
1 MiB each. The authorization parent must be separate from the bundle.
Hash file pins over exact bytes; hash descriptors and ledgers with
`whole_arm_descriptor.commitment`. The following records have strict fields
except the existing score plan, descriptor and ledger contracts:

| File | Content |
|---|---|
| Owner `authorization.json` | `format: "cohort-fake-owner-authorization-v1"`, `store_id`, `request_sha256` (pins `dispatch.json`). Supply it out of band in the exercise; the request cannot authorize itself. This is a trusted-local simulation, with no signature or release authority. |
| Bundle `dispatch.json` | `format: "cohort-fake-dispatch-v1"`, `cohort_id`, `reservation_id` (both `mock-…`), `reservation_sha256`, `build_sha256`, `score_plan_sha256`, and `trace_loss_arm` (`null` for no loss, or a one-based primary-arm ordinal for one simulated trace loss). |
| `reservation.mock` | `format: "cohort-fake-reservation-v1"`, `id`, `not_before_ns`, `expires_ns` (Unix epoch nanoseconds, start inclusive and expiration exclusive). Must still match and be current just before each arm crosses the fake boundary. |
| `build.mock` | `format: "cohort-fake-build-v1"`, `revision`, `tree` (stand-in 40- or 64-digit lowercase hex values), `manifest_sha256`, `fixed_binary_sha256`, `candidate_binary_sha256`. The two binary pins must match. |
| `manifest.mock`, `fixed_binary.mock`, `candidate_binary.mock` | Text stand-ins: one line `fake-manifest:mock-<id>` or `fake-binary:mock-<id>`, respectively, terminated by LF. The tool checks their exact file hashes. |
| `score-plan.json` | `paired-score-plan-v1`, adapter `synthetic-blocks`. Use the usual decision limits, alternating primaries and at most one reserve per arm order. Choose store-wide unique slot IDs. Synthetic descriptor build and binary fields retain their required `null` values; the separate stand-in identity is in dispatch provenance. |
| `ledgers.json` | Object keyed by every planned slot ID, including reserves. Each value is the array of original synthetic ledger objects in zero-based block order. The tool rebuilds `describe` for every slot and rejects duplicate effective blocks. |

The selector counts both arms of each primary in frozen execution order.
The CLI rejects values outside `1` through `2 * len(primary)` before claiming
any input. A reserve can run only after the single injected loss, so it
cannot be selected for injection.

The existing store claims all slots before any fake call, including unused
reserves. A trace-loss injection finishes both arms and may consume the
next same-order reserve; the scorer independently decides whether the
substitution is eligible. `--pause-at N` is a test hook: it stops the process
after the durable start of call `N`; `SIGCONT` continues, with a fresh
reservation check before entering the model. An interrupted or killed
dispatch cannot resume or retry. A `started` row after a kill means the
arm may have run. Captures without a committed hash are incomplete even if
a file exists.

On completion, stdout is the normal `paired-score-receipts-v1` index with
paths and SHA-256 pins for the raw arm streams in the store. A refused,
interrupted, or exhausted dispatch exits `2` with no index. The adjacent
`dispatch` member of each NDJSON block matches the `fake_arms.dispatch_json`
record written before the call. Join `fake_arms.sequence` to `arms.sequence`
to check provenance and `capture_sha256`. Provenance binds both ordered
input commitments, the current arm and attempt, the original score plan
(including limits and all fallback order), and the build and reservation.
The scorer checks the underlying blocks and their hashes; it does not
authenticate the custodian or audit the private store.

The SQLite extension is additive: existing v1 claims and uniqueness checks
stay in place. Fake attempts use their whole effective-work digest as
`input_sha256`; `fake_effective_blocks` additionally prevents reuse of an
individual block, including through relabelled slots or unstarted reserves.
Old opaque mock pins retain their original meaning; the new tables cannot
recover block identities from those commitments. Use the designated store
for every destination and invocation.

Reproduce the two-CLI exercise with
`PYTHONPATH=benchmarks python3 -B -m unittest -v test_fake_dispatch`.
