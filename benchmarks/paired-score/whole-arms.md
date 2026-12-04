# Whole-arm receipts and commitments

The normal `score.py PLAN RECEIPTS --plan-sha256 HASH` command also accepts
`native-blocks` and `synthetic-blocks`. A block is a fresh process in an
ordered arm. A paired effect is calculated from two complete arms, one
effect per independent repeat. Each class keeps its own denominator and
exact integer latency observations. A population below its actual
sample floor is reported as `insufficient-population`. A required but
unmeasured observation is `missing`; a structurally absent metric is
`inapplicable`. Cancellation targets use the exact stop-to-payload-return
population for p99, separately by stop phase; stopped I/O is not completion
throughput or on-time goodput. Shutdown quiescence has its own lifecycle p99,
and sealed work has no completion population. Boundary straddlers remain
diagnostic. The audit's rounded histogram is diagnostic.

## Custodian interface v1

`whole_arm_descriptor.py` has no runtime or scorer dependencies.
`describe(..., ledgers=...)` takes an iterable of ledger **objects** in
zero-based execution order. With the native generator, use the `ledger`
member of each `native_blocks.py ledgers` record in ordinal order. Run
the generator before dispatch. A slot in `paired-score-plan-v1` contains
the usual `id`, `seed`, and `order`, plus `arm_descriptor`. Set the
slot's `ledger_sha256` to `commitment(arm_descriptor)`; for the block
adapters this field pins the descriptor rather than one ledger file.
`seed` is the generator's first block seed for `(master, pair)`.

| Descriptor field | Meaning |
|---|---|
| `format` | `paired-score-whole-arm-v1`. |
| `adapter`, `case`, `load` | Same as the score plan. |
| `pair`, `order`, `master` | Unique pair coordinate, `fixed-first` for even `pair` or `candidate-first` for odd `pair`, and generator master seed. |
| `geometry` | `fixture`, `cache`, `working_set`, `target_llc_bytes`, `elements`, `blocks`, `offers_per_block`, `cutoff_ns`. Use JSON null for unused cache fields. |
| `controls` | Common frozen receipt `control` object; equals the score plan `settings`. |
| `build` | `revision`, `tree` (Git object IDs), `manifest_sha256` (independently pinned exact build manifest); null for synthetic blocks. |
| `arms` | `fixed` and `candidate`; each has `requested`, `effective` (object), `binary_sha256`. Native policy comparisons use the same binary in both arms. Synthetic binary hashes are null. |
| `ledger_sequence_sha256` | SHA-256 over the concatenated 32-byte canonical ledger digests, in ascending block ordinal. |
| `effective_work_sha256` | SHA-256 over the concatenated 32-byte effective-ledger digests, in byte-sorted order, retaining multiplicity. |

`commitment` uses SHA-256 over canonical ASCII JSON: keys sorted,
separators `,` and `:`, no trailing newline, JSON escapes for non-ASCII and
no non-finite numbers. Objects have no positional field order; arrays
retain their original order. `effective_work_sha256` is additional to the
ordered commitment. It removes metadata labels and canonicalizes known
native seed aliases. Only replay inputs contribute to effective work:

| Fixture | Inputs in addition to offer IDs and scheduled arrivals |
|---|---|
| Synthetic | Observation window, class and modeled deadline. |
| Scan | Window, tile and buffer extents, effective data seed and initial offset. |
| Chase, affine/chase, mixed TS/VES | Window, graph seed, table, chains and hops, class and start positions. |
| FILE | Window, effective data seed and native offer deadline. |
| TCP | Window and effective packet seed. |
| Cancellation | Cutoff, work class, and each target's stop phase, offset and pattern. |
| Memory | Cutoff, demand/return action and unit. |
| Shutdown | Cutoff, seal offset and timeout control. |

Other fields, including annotations on individual offers, remain in the
exact ordered ledger pin. Label or score-only native deadline changes
cannot establish independent work. Native validators still reject ledgers
that differ from their canonical generator. The descriptor API and fields
are unchanged; regenerate drafts that used an earlier effective-work
projection before pinning them. No legacy projection is accepted.

The scorer excludes duplicate effective work, including
an audited effective block appearing in two repeats. Pair execution intervals
must not overlap; place all captures on one host and boot clock. The scorer
does not certify independence from digest uniqueness. Within a
cell, the current memory
and shutdown generators replay unchanged ramps and seal schedules when
only the seed changes. A calibrated design with actual preregistered
variation is required before these repeats can support inference.

Independently pin the *whole score plan*, including capacity, bounded
drain, progress and absolute budgets, and primary and reserve order. For
block adapters it uses `contrast.field` for the one changed member of
`effective`; the two values are `contrast.fixed` and `contrast.candidate`.
`offers_per_class` specifies whole-arm scheduled in-window counts. For
shutdown its entries identify the required classes and their sum pins the
scheduled count; the audit classifies phases from actual seal observations
instead of assuming the planned phase assignment. Unclassified shutdown
offers remain in the audit as `unknown/work` and make the arm ineligible
for inference or a quality reserve. Other fixtures reject undeclared
classes, including `unknown/work`. The signed plan should
retain the separate geometry and observation/qualification documents.

Each `paired-score-receipts-v1` attempt has `order` and `fixed` and
`candidate` entries, each with a `path` to the original bounded NDJSON and
its raw-file `sha256`. There is no `ledger` path in an attempt. Native
streams use the exact `native_blocks.py` receipt shape. The scorer reads
existing files and re-audits the raw blocks; it never dispatches, opens a
sealed cohort, or trusts embedded metrics. Its structured `qualification`
references the build, descriptors, arm hashes and observed metrics. That
report is evidence about the supplied records. It cannot itself
authenticate the custodian, reservation, dispatch, or release run.

Synthetic blocks are deterministic boundary controls. They use the common
`fixture`, `load`, `pair`, `arm`, `order` (array of arm names), `block`,
`seed`, `ledger`, `ledger_sha256`, `started_monotonic_ns`,
`finished_monotonic_ns`, `status`, `raw` envelope, with `fixture` set to
`synthetic`. `ledger` and `raw` are the existing synthetic ledger and
capture formats. The raw synthetic `arm` contains the effective mode
object and its `settings` must match the plan. Native and synthetic
capture formats cannot substitute for each other.

Synthetic ledgers require `window_ns`, which must equal the frozen
`geometry.cutoff_ns`. An optional ledger `cutoff_ns` must be the same
integer. Optional cutoff or window fields on the stream record, raw
capture, or top-level plan must agree with the same window. Offer
eligibility, scheduled time, and drain elapsed time all use this window.
An equal alias affects the exact ledger pin and leaves the effective-work
pin unchanged.

Run CPU is summed from the measured CPU scope of each block; peaks are
maxima over complete observations for the same scope. A missing block
observation leaves the comparative metric missing. Diagnostic RSS and
retention samples, lifetime CPU, and known lower bounds remain separate.
Missing exact charge, drain, or retirement observations prevent a pass even
when a paired timing interval is supported. The usual same-order reserve
rules apply only to matched capture-quality failures; a missing, truncated,
misbound, or unsupported arm cannot authorize substitution.
