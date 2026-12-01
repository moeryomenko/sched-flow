# CPU allowance settlement

This private §17.3 profile uses the CPU admission ledger and worker fabric.
An empty `grants::profile` selects central-only admission. No installed
interface enables grants; in particular, the hosted fixed pool uses the
central ledger.

## Binding and spending

- The provider owns one typed, exclusive slot per configured core, with at
  most 256 slots. It keeps backing and the ledger live through the last
  holder acknowledgement. `reserve` and `maximum_outstanding` are vectors
  of whole modeled units. A nonzero outstanding bound requires a positive
  reserve for that dimension; an outstanding bound of zero disables grants
  in that dimension. The bound is aggregate across all holders and classes
  and includes spent but unacknowledged credits.
- Issuance is all-or-none. It reserves a free holder slot, moves the same
  credits from `A` to `E` at the root and selected class, and leaves at least
  the configured reserve in both. Ordinary central spending can use that
  reserve. Only Fixed mode can issue grants. There is one live generation
  per core; the provider cannot top it up or reuse its slot before final
  acknowledgement.
- A token identifies the ledger, core and slot generation. Tokens and
  reports borrow the ledger lifetime and cannot survive its destruction.
  Generations advance monotonically in a slot; an exhausted generation
  fails issuance instead of wrapping. Tokens are private provider
  capabilities, not transferable execution permission.
- The holder can fund a whole immutable segment charge from its grant.
  The ledger still checks the core, class, placement, dependency readiness,
  lifetime reservation, hard segment limit, deadline, operation seal, and
  permits at ordinary commit. Grant spend and permit acquisition are
  serialized by the ledger gate. A failed or duplicate commit does not
  spend. Segment exit returns permits only. The fabric accepts an optional
  grant hint for core-pinned work; if the hint cannot fund the entire
  charge, dispatch can use the full central charge. Both sources are
  included in speculative wake routing; an operation never mixes them.

## Report and recall

1. The holder prepares an interim packet after spending. Preparation freezes
   the unreported spend as a delta without settling it. The holder may
   continue spending until recall or release preparation. Packet amounts
   are in fixed-point credits. The only pending packet is retrievable
   unchanged until acknowledged; after settlement, additional unreported
   spend can be prepared. An empty interim report is rejected.
2. The issuer may request recall at any time. The ledger bars new spends
   once recall is serialized but conservatively keeps all unacknowledged
   credit in `E`. Recall, clock advance, a parked worker, and permit release
   cannot reclaim it. On recall, the holder sends any outstanding interim
   packet first. The holder then prepares a final `release` packet with
   remaining spend and unused credit; voluntary release uses the same path.
   The issuer reclaims unused credit only when it accepts that final packet.
3. Settlement accepts only the exact packet prepared for the current
   generation and next sequence. It treats older acknowledged sequences
   as duplicates without applying credit again. It rejects future or
   altered pending packets and packets from another generation or ledger.
   A stale timestamp or a busy gate leaves the packet available to retry.
   No history of retired packets is needed. A slot can only prepare one
   nonempty interim packet per unit of spend and one release, so its
   sequence cannot wrap.

The provider must service recalls and report retries independently of
ordinary work; it can check `recalled_grant`, prepare packets and settle
them without queue slots, permits, or traffic credits. The fabric blocks
reissuance against a conflicting accumulation turn. A timed age check can
recall conflicting idle allowance even with no other wake, and applied
settlement rechecks parked workers. `finish()` bars new grants, recalls
current holders and preserves the report path until all acknowledge. With
caller-driven workers, pass timestamps in the same logical time domain
and drive again after settlement. When using `run()`, omit explicit
management timestamps to use its steady clock. An unresponsive holder
can delay admission, policy activation and retirement indefinitely.

## Accounting boundaries

Root outstanding credit equals the sum of class outstanding credits; the
sum of class available credit does not exceed root available credit. For
each root and class dimension, `A + E <= B_active`. Issuing and spending
from a holder preserves the total; settlement first refills to its
timestamp using pre-settlement `E`, then reduces `E` by the reported spend
and return. Spending acknowledgement creates headroom for future refill
only. Unused return credits `A` up to available headroom.

A rate-only update advances with old rates to the update instant before
installing the new ones. A burst or mode change with live holders records a
pending target and recalls all holders. A retry of that target reports
`drain_required` until it activates; a different target is rejected while
one is pending. The old policy remains active through the last receipt.
During reconciliation, refill uses the old rates and the smaller of the
active and target caps in each account. If outstanding credit meets or
exceeds that limit, available credit is zero. After an unused return `u`,
the provisional account balance is
`min(A + u, max(0, min(B_active, B_target) - E_after))`. If the provisional
class balances exceed the root balance, class-order clamping discards
the excess to keep them paired. This conservative period can defer work
until settlement or competing work spends credit. A timed deficit still
receives a refill wake if every charged dimension can be funded together
under the effective paired limits at the computed time. The wake projection
accounts for earlier classes' refill before allocating the remaining root
balance, just as the ledger does. The final acknowledgement advances the old
interval and activates the target without backdating refill or manufacturing
initial balance on a burst increase.

The slot and packet operations are bounded by the fixed vector dimensions
and holder limit. Ledger transitions attempt the existing gate once; the
fabric serializes its management operations with dispatch. This profile
retains the central admission gate for a holder spend and makes no
throughput or latency claim.
