# CPU worker fabric

The private fabric accepts caller-backed typed slots, core counters, and lane
bindings. It does not create threads or allocate work storage. A caller-driven
provider gives each lane to one driver, uses one monotonic nanosecond time
domain, and drives again when a dependency becomes ready, a permit is released,
control changes, or the chosen wake time arrives. Never mix the injected
`drive()` clock with the steady-clock `run()` loop. `run()` can be called by
an explicitly owned agent and uses the fabric's per-lane parking predicates.
The installed hosted pool allocates these records at setup and explicitly
owns its configured `std::thread`s. Its one logical core group limits only
aggregate concurrency; it makes no claim to know the threads' physical cores.

The provider validates class authorization, pins lifecycle resources before
publication, and supplies lane-to-core bindings and the permitted vector
placement domain. CPU topology discovery, native affinity, kernel capability
validation and storage-account integration for managed-flow stages are
separate integration work.

Publication attempts the queue gate once and either reserves a slot or rejects
the operation. The stable slot arena has separate indexes for ordinary and
reserved free slots and one identity index for all occupied slots. Each
storage owner has intrusive task-pending, vector-pending and control queues.
Each queue family has an ordered slot index for traversal across owners.
Publication rotates across compatible owners, using other free slots when
their storage is full. A lane with a zero core permit limit can process
control. Payload placement requires a compatible lane with a usable limit.
Dependency-blocked entries move to a payload queue when readiness is
published. Dependencies with a deadline or bounded stop observation remain
visible to control checks. Assessment merges eligible payloads and control
checks in ascending slot order. Selection and wake routing traverse the
relevant queues in cyclic slot order and can take compatible work from
another owner. A task-only lane skips vector-pending entries during selection.
Locality wins only a tie between unaged requests. The scan considers control
between useful work, then deadline/priority within eligible classes with
positive weighted quotas. Age or a bounded count of bypasses takes precedence
over priority. The fabric gate owns the bypass epoch, which advances once
per ordinary useful dispatch attempt before authoritative admission. Ready,
assessable records reach their bypass limit at a stored epoch. Leaving
eligibility pauses the count. Staged producers initialize a paused count
and only the coordinator starts it during adoption. Segment continuation
resets the count and an immediate continuation does not advance the epoch.
Rebasing saturated or active thresholds at epoch exhaustion preserves
counts across rollover. An aged request reserves the dimensions in which
its class conflicts. Unrelated classes and dimensions may continue. When
a compatible core has space, the oldest funded turn reserves one global
permit and one place on a compatible core. Surplus permits remain available.
A request with every
compatible core saturated retries on settlement without blocking unrelated
global capacity. Dependency work retries on `ready()`.

The queue gate protects the parked, signaled, and reserved-lane indexes
and timer ownership. Wake routing uses fixed vector and core-group indexes
to find compatible parked lanes and tries signaled lanes first. Publication,
readiness, cancellation, and close capture stable condition variable targets
under the gate and notify after releasing it. Each waiter rechecks its flags
and timer against current state. The wake plan accounts for traffic and permits:
it subtracts the imminent dispatch and each routed payload from a copy of
the current class and root balances and core and global permit counts.
An in-flight payload wake is counted in later plans until the worker
rechecks or the item loses eligibility. No wake spends real ledger credits
or acquires an active permit; only commit does that.
All sibling lanes look up the same projected counter through their validated
core group representative. Reserving a wake subtracts one global permit and
one permit from that group. The imminent dispatch is charged to that same
projection before accounting for routed wakes.
Stop and RET acknowledgement can wake a control lane independently of
payload permits. One parked lane owns the earliest actionable refill or
deadline timeout; on expiry, an incompatible timer owner routes progress
to a compatible parked lane. Assigning work to the timer owner transfers
the timer to another parked lane if needed. The gate and recheck close the
publish-to-park race. Full retirement notifies every parked worker to exit.

The queue gate serializes ledger sessions, commits and settlements from this
fabric. Each inspection samples accounting time and prepares the ledger once.
Publication and dependency readiness establish whether each record needs
per-item advisory assessment. A record with zero traffic, no grant or
deadline, and no bounded stop observation cannot lose advisory funding
with time, replenishment, settlement, recall or policy changes. Cancellation
still moves it to control under the gate. Selection and wake routing use
this classification with current permit projections and the same aging and
turn ordering as other records. Authoritative commit checks every payload.
Work with mutable advisory constraints follows the full ledger assessment
path. For staged adoption the coordinator can skip a second ledger session
when no adopted slot needs that assessment.

The task and vector queue bitmaps provide the structurally ready payload
sets. The queue gate adds a bound-core classification at direct publication
or staged adoption and removes it before slot reuse. The bound bit and core
group number are represented by fixed bitmaps across slots. SMT lanes on
the same physical core share the same group number. Selection intersects
these bitmaps by word, then evaluates current permissions, traffic,
service weights and ranks in circular slot order on the compatible subset.
Unbound work and single-core fabrics use the existing capability queues
directly. Control delivery keeps its separate placement and progress rules.

Readiness holds projected traffic balances. A grant-enabled fabric provisions
two bounded scratch slots at construction for optional grant projections.
Each live projection owns its scratch slot under the queue gate. This lets a
prepared selection coexist with a nested wake fallback. A projection releases
its scratch before waiting or calling dispatch. The ledger initializes the
grant view only when grants are live and clears the view when none remain.
Standalone ledger projections own their grant storage and copy by value.
A lane with no selection can reuse that projection when registering its park
under the same gate, provided the next known accounting wake is still in the
future. A lane that could serve the projected turn would have selected it
before parking. Preparing a new transaction after the wait incorporates all
changes made while the gate was released. A recall that changes state requires
a fresh inspection. No receiver, payload or retirement transfer runs under
either gate.

While a steady-clock worker inspects a backlog, a producer that misses the
queue gate can try the ingress gate. This applies to any lane count and core
grouping, including SMT siblings. Ingress activation is contention-driven:
uncontended publication still takes the direct queue-gate path and does not
touch the ingress gate. The open window hands the ingress producer ownership
of free-slot selection and identity insertion. The producer initializes the
SAFE reference and links the slot into the bounded ingress FIFO before
reporting acceptance. Scheduled queue membership, the ledger, and wake
reservations remain coordinator-owned. The reserved and application free
pools cover both paths.

For a staged publication, the ingress gate owns slot reservation, identity
insertion, and FIFO linkage. Acceptance linearizes when the staged record is
linked and `ingress_count_` advances; invalid, full, closed, or busy results do
not publish an identity. The coordinator closes the window before taking the
ingress gate, then adopts every record accepted before closure in FIFO order.
The queue gate serializes adoption with `stop()`, application cancellation,
and `finish()`, so those operations see each accepted identity after adoption
and before they can release storage. Slot capacity returns only when
retirement removes the identity and returns the stable slot to its free pool.
An open-addressed index maps each operation context to its current slot.
Reservation installs the mapping under its existing direct or ingress gate.
The coordinator removes it under the queue gate before releasing the slot.
Deletion shifts the affected probe cluster to preserve reachability. Probes
are bounded by the table size and never leave tombstones. Lookup and deletion
use slot indices only under these gates. The identity bitmap remains the
lifecycle traversal order.
Staged records reserve contiguous global publication order while the queue
gate is held and commit that order prefix during adoption.

The worker closes the window before selection and, if a producer entered it,
takes the ingress gate while still holding the queue gate. This is the only
two-gate acquisition order. It adopts staged slots in publication order. The
first readiness pass establishes a scoped advisory projection under the queue
gate; adoption classifies only the new slots against that same logical time,
then updates deadline and actionable refill wakes and aged-turn state for
those slots. The refill check uses the installed accumulation turns. The
incremental session releases the ledger gate before grant recall. Existing
records are reassessed on the next loop. A publication timestamp later than
the sampled logical time cannot make a new record aged in this pass; the next
full pass advances time and checks aging. If incremental classification finds
a new grant-conflicting accumulation turn, recall runs under the fabric gate
and forces a fresh full pass before selection. The projection never authorizes
execution: commit checks current accounting immediately before the callback.
No assessment session crosses a gate release or callback. The worker never
waits on a notification for staged work. If it claims a slot to query an
external stop token, it routes staged wakes before releasing the gate.
Cancellation, readiness, finish and retirement still take the queue gate and
therefore see every accepted slot once they can access it. A producer outside
this window can still receive busy. Injected-clock publication uses the queue
gate throughout.

Each queue slot owns one SAFE publication/work reference through its ledger
segment. Dispatch commits the entire plan on the actual lane immediately
before invoking the finite work body; settlement returns permits without
refunding tokens. A stopped deferred entry does not run. An accepted owner may
supply a retirement hook with an already reserved slot on an independent
RET lane. The hook transfers the drain reference outside the gate and must
return promptly; completion waits for the acknowledgement. Rejection leaves
cleanup with the publisher. `stop()` and `ready()` are provider control calls
and may take the short queue gate; they are not a protected generic stop
callback thunk. The hosted schedule sender observes stop without registration.

Queued control outcomes can refresh before a lane claims them. A provisional
wake inspection can temporarily route a different classification while the
original queue entry remains in place. The fabric freezes the segment's
outcome before handing off callback retirement. The record stays occupied
outside the scheduling queues until both retirement submission and
acknowledgement have occurred, in either order. The fabric moves the detached
delivery action out of the slot via the SAFE
finalizer and releases the slot before calling a receiver. Successful data
delivery after asynchronous retirement uses a compatible lane. The pool's
close path never needs an ordinary slot: `finish()` rejects new work and
preserves accepted work until all slots and detached receivers retire. This is
conditional on finite active work, readiness/cancellation of deferred work,
and callback retirement progress. It does not preempt application code or
join any caller-owned agent.

A private provider may bind [per-core allowance grants](../grants/README.md)
at construction. Such a provider owns the independent report service.
Grant-funded work still follows the same selection and commit path. Report
settlement can wake deferred work, and closing with live holders waits for
final grant acknowledgements alongside the existing retirement conditions.
A finite vector step that yields releases its permits. The next segment
keeps the operation's placement and grant hint but acquires permits and
pays the full charge again. It can use the central ledger if the grant
was recalled or has insufficient usable credit.

The worker-owned loop can commit up to four consecutive segments of a sole
vector operation. It reacquires the queue gate after each segment, settles
the current segment, and creates a fresh SAFE work reference. When the slot
is still alone, no delivery or grant is outstanding, and shutdown has not
started, it can commit the next segment on the same permitted lane. The
ledger checks the new plan, deadline, permits, and bounded stop observation
before charging the segment. Every kernel step runs with the queue gate
released. New publications can enter during a step and force arbitration
at the next boundary. A declined commit or exhausted budget puts the next
segment back in its owner's queue. Consecutive commits each count toward
weighted service and toward the worker's maintenance interval. Caller-driven
turns continue to dispatch at most one segment.
