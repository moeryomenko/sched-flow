# Offline paired benchmark scoring

The scorer reads one case at one load point. It uses the frozen budgets in
[`benchmarks/README.md`](../README.md#measurement-and-decisions) and reports
measurements, missing observations, and decisions. It does not launch a
binary, generate a workload, or open a sealed cohort.

```sh
python3 -B benchmarks/paired-score/score.py \
  plan.json receipts.json --plan-sha256 "$independently_recorded_plan_sha256"
```

Exit codes: `0` pass, `1` fail, `2` malformed plan or receipts index, and
`3` inconclusive. Codes `0`, `1`, and `3` produce a JSON report. Individual
missing, contradictory, or mismatched captures appear in the report. The
comparison `status` applies to the inputs and observations; `release_status`
is inconclusive for all currently accepted adapters. A synthetic pass
verifies scoring logic only. A matching digest binds bytes; it does not
authenticate a receipt, prove execution order or independence, or qualify
a platform, release binary, fixture, or resource allocation.

## Freeze the plan before capture

The `paired-score-plan-v1` JSON object contains:

| Member | Required content |
|---|---|
| `case`, `load` | Nonempty names identifying one fixture and one operating point. |
| `adapter` | `synthetic`, `native-scan`, `native-cpu`, `native-io`, or `native-pressure`. |
| `classes` | Names of all required work classes, including the smallest legal background class when applicable. |
| `offers_per_class`, `window_ns` | Required in-window offer count for each class and the common cutoff in ns. A required class with zero offers remains inconclusive. |
| `settings` | Effective invariant settings validated for the adapter, identical in both arms of every slot. |
| `contrast` | `{"fixed":…, "candidate":…}`. For native CPU, also name the one changed mode using `"field": "admission"`, `"prefetch"`, `"cache"`, or `"load"`. Other CPU modes must match. |
| `capacity_bytes` | Hard bound on peak retention charge (retained plus valid future promises). |
| `drain_budget_ns` | Maximum ns from observation cutoff to end of drain. If the fixture is already drained at cutoff, that elapsed time is zero. |
| `progress_budget_ns` | Absolute bound in ns from scheduled offer to retirement, keyed by required class. |
| `objective` | `{"kind":"guardrails","targets":[]}`, `{"kind":"latency","targets":["class",…]}`, or `{"kind":"cost","targets":["cpu_seconds_per_on_time"]}` (or `"peak_retained_bytes"`). |
| `absolute` | Object keyed by class or `@run`, with optional absolute budgets for their ratio metrics. Use `{}` if none apply. |
| `primary`, `reserve` | Lists of `{"id":…, "seed":…, "order":…, "ledger_sha256":…}` for all primary and reserve slots. IDs, integer seeds, and ledger digests must each be unique. `order` is `fixed-first` or `candidate-first`. Primary orders alternate. Use an empty list for no reserves. |

Use the exact independently generated ledger bytes for both arms. Freeze load
geometry, seeds and class mix before tuning. The receipts index is a separate
`paired-score-receipts-v1` JSON object with `plan_sha256` and a `pairs` object
keyed by slot ID. Each attempted slot records its `order`, `ledger` path, and
`fixed` and `candidate` objects containing `path` and `sha256` for the raw
captures; omit an arm when its capture is missing. Paths are relative to the
receipts directory unless absolute. The optional CLI pin must be supplied
from an independent record; a matching pin in the receipts index alone
demonstrates internal consistency only. The report retains expected and
observed file hashes, paths, and per-arm reasons. A readable malformed file
still has an observed hash; an unreadable file does not.

Sixteen primary slots (eight per order) and two reserves (one per order) are
one supported design. Sixteen pairs give an exact ≥95% two-sided interval
with endpoints at the fourth and thirteenth ordered effects. The scorer
accepts a different preregistered primary count of at least five; five alone
cannot produce a finite 95% two-sided sign interval. Before capture, choose
a count appropriate for the required precision and expected variability.
Rotate order, use fresh processes and independent input seeds, and keep the
machine and its resource envelope matched. These are execution conditions
the caller must establish independently.

A reserve can replace the earliest primary of the same order only after both
primary arms match their pins and effective settings and one or both fail
the trace-loss, unsubmitted-offer, or producer-lag check. The reserve must
jointly pass those checks. A missing capture, mismatched contrast, insufficient
tail floor, undesirable result, or observed hard failure does not authorize
replacement. No more than one reserve per order can be used. The report keeps
all attempts, including unused reserves and invalid primaries. A validated
hard fixture violation observed in any matched arm is a failure even if its
pair cannot be used for timing.

## Measurements and decisions

- Offers scheduled in `[0, cutoff)` form the denominator for rejection and
  unfinished fractions; submission must occur before cutoff. A terminal
  observation at cutoff is included; later disposition is not an in-window
  completion. Pending admission, late acceptance/rejection, expiry, failure,
  and never-submitted offers are distinct. Accepted unfinished age is
  `cutoff - scheduled_offer`; comparison uses zero only for an observed empty
  outstanding cohort. Offers scheduled at or after cutoff are counted
  separately. A due offer has `deadline <= cutoff`; a rejected, unsubmitted,
  failed, expired, or unfinished due offer is an all-offer deadline failure.
  Accepted-only misses use the due accepted denominator. On-time goodput
  counts useful completions by both cutoff and their individual deadline.
- The producer-lag gate uses the empirical nearest rank even for short
  captures: `100 * count(lag > 250000 ns) <= submitted`. Report it overall
  and by class. This capture-quality gate is independent of the tail floor
  for comparative claims.
- Exact progress bounds use observed retirement timestamps, not callback
  entry. Report missing retirement, useful completions, and drain/capacity
  accounting separately. Process CPU per on-time completion, peak retained
  bytes, and incremental peak RSS have their own run scope (`@run`). A
  single-class run has the same cost scope as its class; a multi-class run
  needs separate class-scoped evidence as well. Never distribute process
  CPU, RSS, or memory by counts or treat an unmeasured class as free. A
  known retention or charge peak in any class bounds global peak charge
  from below, even when exact global charge is unavailable. Do not sum
  class peaks. Sampled lower bounds can establish a hard violation but
  cannot certify exact capacity or become exact comparative peaks.
- Nearest ranks use completed observations in each arm, pair, and class.
  Suppress p99 below 10,000 observations, p99.99 below 1,000,000, and p99.999
  below 10,000,000. Do not pool processes or classes to meet a floor.
  Extreme percentiles are descriptive only. The single-capture adapters
  read JSON documents; the [whole-arm adapters](whole-arms.md) read and audit
  bounded NDJSON streams and compute exact ranks within an arm.
- Each selected pair contributes one candidate-minus-fixed effect for
  fraction and age budgets or one candidate/fixed ratio otherwise. The
  scorer reports an exact distribution-free sign interval for the median
  effect across independent pairs. With `n` pairs, take the largest order
  rank `k` for which twice the lower `Binomial(n, 1/2)` tail through `k-1`
  is at most the predeclared error rate; use endpoints `x[k]`, `x[n+1-k]`
  in 1-based indexing. Pair effects must represent the same case/load
  population after accounting for order. The interval does not treat the
  offers within runs as independent, and is not a family-wise interval for
  all guardrails. For several predeclared latency targets, divide the 5%
  error rate by the number of targets before checking for one supported 10%
  win. A cost objective tests one predeclared run metric.
- An inclusive budget passes when its entire interval is on the allowed
  side, including equality. It fails when the entire interval violates
  it. A crossing interval, an unavailable effect in a selected pair, or
  too few independent pairs yields inconclusive. A zero baseline, or an
  undefined CPU denominator with observed CPU, can activate an applicable
  absolute budget. In that case compare candidate values for the whole
  cohort in absolute units, rather than mixing ratios with absolute
  values. Missing evidence and tail-floor failures do not activate that
  fallback. It does not replace the required relative objective. For an
  absolute comparison, `threshold_exact` records the actual decision value
  as a rational string; the numeric `threshold` is for display.

## Accepted raw inputs and limits

The scorer revalidates the raw captures referenced by the receipts. Embedded
summary objects are ignored. Scan and CPU reports retain the validated queue
timing and sample count per class and overall. Scan service time measures
execution start to end. CPU stage elapsed time and summed segment execution
time are separate. The segment sum uses each in-window completion with all
expected segment start and end timestamps, even if a separate trace record
was lost. `n` counts complete totals (including measured zero), `partial`
counts completions with some segment evidence but no complete total, and
`missing` counts completions without segment evidence. These diagnostics
do not qualify a timing comparison when the trace-loss gate fails.

| Adapter | Validation and effective settings | Availability |
|---|---|---|
| `native-scan` | `evaluate.validate_accounted_run`; settings `"authoritative-v1"`; effective work `"split-avx2-affine-f32"`. | Raw managed scan capture with verified work and measured CPU. No distinct policy arm, bounded drain, or incremental peak RSS. |
| `native-cpu` | `cpu_workloads.reconcile`; settings object with `topology`, `controls`, `threads`, `work` excluding seed-dependent `graph_hash_u64`, and `invariant_modes` containing the mode keys other than the changed field. | Validates mode, placement, endpoints, and external sibling coverage. No measured bounded drain or integrated SMT throughput arm. |
| `native-io` | `replay.validate_ledger`, `check_native_offers`, `reconcile`, and `file_delays` or `tcp_delays`. Settings are `cpu` and `binary_sha256` plus FILE `backend` and `arena_capacity_bytes` or TCP `socket_capacity_bytes`. | FILE `fixed` and `repeat` use the same path in the accepted fixture; the effective arm is the backend. TCP uses `actual_backend` and distinguishes fallback from an observed multishot arm. Lifetime CPU/RSS and sampled retention are labelled separately. The TCP receipt does not establish a trace-loss count. |
| `native-pressure` | Canonical `workloads.native_input` and `reconcile` plus mapped sample and observed retirement checks. The effective arm is the workload mode; settings are the recorded CPU when present. | No matched comparison arm or deadline/success population. A settled cancellation or memory return is not assumed to be useful work. Sampled memory/RSS and a reclaimed byte count do not prove exact capacity or outstanding obligations. |
| `native-blocks`, `synthetic-blocks` | [Whole-arm descriptors and receipts](whole-arms.md), with one bounded audited block at a time. | Raw native development evidence or synthetic boundary controls; each independent pair must have two complete arms. |
| `synthetic` | Raw ledger and raw per-ID lifecycle rows plus independent counters, described below. | Deterministic controls of pass, fail, incompleteness, and uncertainty. Never release evidence. |

For synthetic controls, the ledger object has
`format: "paired-score-synthetic-ledger-v1"`, `seed`, `window_ns`, and
`offers` (`id`, `kind`, `offer_ns`, `deadline_ns`; deadline can be null).
The plan and ledger `window_ns` must agree. Optional `cutoff_ns` fields
and optional window or cutoff fields in the capture must agree with that
same integer window.
The capture object has `format: "paired-score-synthetic-capture-v1"`,
`trace_sha256`, `arm`, `settings`, `lost_records`, `drain_end_ns`,
`outstanding_after_drain`, `resources`, `runtime_counts`, and `events`.
Each event has a contiguous ledger `id` and `submit_ns`, `accept_ns`,
`terminal_ns`, `retire_ns`, and `outcome`. Use null for an unobserved event
and one of `success`, `rejected`, `expired`, `failed`, or `stopped` for an
observed terminal disposition. The independently supplied `runtime_counts`
keys are `offered` (submitted), `accepted`, `rejected`, `delivered` (all
accepted terminal outcomes), and `retired`. They must reconcile with the
event rows. Resource inputs are `cpu_ns`, `peak_retained_bytes`,
`peak_charge_bytes`, `rss_baseline_bytes`, and `rss_peak_bytes`;
`resources.by_class` may supply these same raw counters with explicit class
attribution. Absent raw resource measurements stay unavailable. Use this
format for tests, not to fill observation gaps in native receipts.
