# CPU admission ledger

This private ledger implements the central accounting gate in specification
§§16–17. It has no installed declarations. Pair it with an already accepted
flow frontier, its operation control, and the worker's immutable segment plan.

## Units and configuration

- Each vector is ordered as modeled read lines, write work, irregular access,
  and prefetch requests. Irregular access is an additional admission dimension;
  its charge does not imply additional physical bytes. The profile chooses the
  model units. `round_charge(amount, unit)` rounds a nonnegative amount up to
  those units and rejects a zero divisor. The worker must include packing,
  conversion, tail processing and publication in the charge and must execute
  the plan selected before attempting admission.
- Bursts and segment charges use whole modeled units. Rates use whole modeled
  units per second; a credit is one billionth of a modeled unit. Bursts above
  `UINT64_MAX / 1'000'000'000` are rejected. Rates can use the full unsigned
  64-bit range. Snapshot balances are in credits; shadow charges are in whole
  modeled units and saturate per dimension at `UINT64_MAX`.
- `tick` is unsigned monotonic nanoseconds relative to one caller-selected
  origin. `to_tick` checks signed nanosecond input before conversion. The
  runtime supplies one trusted, bounded, nonthrowing provider clock reader.
  The ledger samples it under the gate, so no successful contender can
  account against a time sampled before another admission. An explicit
  timestamp is for a caller-driven logical clock or deterministic tests.
  A sample older than the last accounted one is stale. A deadline is
  exclusive at the accounting timestamp.
- The root's rate and burst cover the sum of all six class buckets, including
  private rescue; there is no lending. Fixed startup is full; Observe startup
  is empty. Fixed always enforces the current bursts as well as the
  configured hard maximum segment charge. Observe ignores traffic limits,
  records each whole shadow charge once in root and class, and still enforces
  the hard segment charge bound and the same eligibility and permit limits.
  The maximum declared outstanding charge is bounded by the product of the
  global permit count and per-segment maximum in each dimension.

Refill adds `elapsed_ns * rate` credits, capped by remaining room. The
implementation tests against `room / rate` before multiplying; reaching a
full bucket discards all excess, including fractions. Zero rates preserve
the current balance. For every dimension, the sum of individually clamped
class balances is no greater than the smaller of the summed class capacities
and the summed unclamped class balances. Those bounds are at most the
corresponding root bounds. This proves paired refill and also proves paired
clamping on configuration change. Commits subtract equal charge from the
selected class and root, preserving the invariant. Within one fixed policy
interval the cumulative software charge is bounded by the initial available
credit (at most burst) plus elapsed refill; this is not a DRAM traffic bound.

`try_reconfigure` validates a complete policy, refills at old rates to the
change instant, and then clamps to the new bursts. Increasing a burst keeps
the existing balance. When leaving Observe, it first requires no active
segments or pending permit settlements, then installs zero balances in root
and all classes. The owner pauses Observe selection if needed to reach that
condition, drains any additional obligations outside the ledger, and wakes
the selection loop to recheck the new policy. The hard charge bound and
global/per-core permit limits are set at binding. Adaptive controllers can
apply new enforced policies through the same reconfiguration operation.

## Storage, execution and settlement

1. Construct the ledger and typed core slots in caller storage. Configure
   once, before publication. Slots are exclusive to this ledger through its
   lifetime and may include unusable (zero-limit) cores. Publish the binding
   with release/acquire ordering. All callers and segment records must retire
   before the ledger or core storage is destroyed.
2. Construct each immovable `segment` in already reserved storage with a
   unique control `work_ref` and its checked plan. The provider owns the
   remaining immutable plan fields and supplies the actual core index.
   `eligibility` reports pinned dependency readiness, lifetime reservations
   and authorized class/placement (including ISA and rescue authority) for
   that attempt. The caller must keep these conditions valid through commit;
   the ledger does not acquire another resource or call out to check them.
   Root sealing and descendant rights are handled by the frontier owner.
3. Use `try_commit` only after claiming dependency-ready work on the intended
   worker, immediately before execution. The gate serializes ledger state.
   The no-change RMW on the existing operation-control word is the successful
   commit's authorization point. An earlier stop/terminal `seal()` on that
   word denies admission; a later seal cannot roll it back. The gate prevents
   any other observer from seeing the paired debits and permit increments
   partway through. On success, execute the plan after bounded bookkeeping
   without an ordinary queue hop. On denial, no charge or permit is acquired;
   elapsed refill can still advance. The caller consumes only `committed` as
   authorization.
4. Publish status and required stores before calling `try_settle`, including
   on abandonment after commit. A successful settlement retires the core
   and global permits once, with release ordering, and never refunds charge.
   If the gate is busy, hand off ownership of the same stable record via an
   independently reserved exit path with release/acquire publication. The
   record's work reference blocks the operation-control finalizer until
   record destruction. Keep the ledger, record and provider lifetime
   reservations live through the last call. Destruction with active permits
   is a contract error; destruction after settlement retires the work
   reference outside the gate. Use a fresh record for every subsequent
   segment and return permits before any asynchronous wait.

The protected gate attempts never wait, allocate, notify user code, or scan
the core array. After one test-and-set, a successful attempt touches at most
seven fixed four-dimensional buckets and one core slot. Commit also uses
one lock-free stop-authorization RMW. These are operation bounds rather
than platform latency guarantees. Setup's validation of the typed core span
is not a protected path.

The fabric also uses a scoped assessment session while holding its mutex.
One gate acquisition samples or validates accounting time and prepares
refill and pending-policy clamps once. The session produces a speculative
traffic projection, reads permit availability for each validated core group,
and assesses the queued candidates without acquiring permits, charging
traffic, or recording Observe charges. Its bounds are proportional to the
candidates and core groups inspected. With live grants it also copies
four fixed bitmap words and the usable holders they name. Issue, recall
and release preparation update those bits under the ledger gate. Recalled
holders stop appearing in the usable bitmap, but all still-outstanding
traffic remains in the root and class projections until settlement.
Owning copies and borrowed scratch initialize and read holder storage only
for set bits. Speculative spends update the projection's own balances.
The session ends before recall or any other guarded ledger operation.
The fabric prepares a fresh session after recall changes state and returns
borrowed scratch before unlocking or parking. The eventual commit still
checks fresh time and authorizes the operation independently.

## Deferral

Use the decision's reason to register progress before parking. `refill`
returns the earliest absolute retry time, obtained by adding the longest
of the ceiled positive deficit/rate delays to the accounting timestamp,
assuming the same policy and no further consumption. A funded dimension
contributes zero, even at rate zero.
`zero_rate` and `clock_range` cannot yield a timed token retry; they require
a policy/plan change or an error. Reconsider `oversized` using a smaller
plan or reject it. Dependencies and lifetime capacity have their own
completion and release sources. Permit deferrals wait for the corresponding
core or global release. Honor deadlines and stop independently of the
reported resource reason. For `contended` (including settlement), the
integration must have a bounded timed retry on a live independent service
path. It must not depend on an unrelated permit release to make progress.
The worker owns wake/park rechecks, fair selection and accumulation turns;
the central ledger does not implement a worker loop. A provider can opt into
[per-core allowance grants](../grants/README.md) using the same gate. A
`grant_return` deferral rechecks on grant settlement or configuration change.
