# Experimental capacity controller

The adaptive proposal path takes stable worker identities and optional
physical-core identities, both including their lifetime generation. It
reserves floors before discretionary bytes. Each core has one entitlement,
split among its workers by their positive integer weights. Unknown cores use
one entitlement per worker. Saturated requests return capacity to eligible
peers. Integer remainders rotate by stable identity and epoch. The function
uses caller-owned scratch and does no allocation or synchronization.

A valid worker sample updates fixed-point demand using refill misses and
utilization. Remote backlog and overflow do not increase worker demand.
The controller projects the current grants onto hard constraints first,
then applies eligible decreases ahead of eligible growth. Pressure overrides
floors and residence. The caller supplies the worker budget after any
transfer quota and reconciles each proposal with acknowledged owner credit
before publishing new grants.

The experimental installed entry point is
`<sched-flow/memory/adaptive.hpp>`. Construct an `adaptive_cache` to obtain
participating worker resources and a shared scheduler resource. Pass the
worker span to the hosted pool or runtime options. The ordinary system and
fixed resource entry points select their existing policies.

Construction allocates control storage and reserves resource backing. Invalid
options throw `std::invalid_argument`; unavailable slab backing throws
`std::runtime_error`; allocation can throw `std::bad_alloc`. The worker span
is borrowed from the controller. Copy the resource handles to keep their
backing alive after controller destruction. Keep the controller alive while
adaptive changes are desired.

The scheduler services the controller at its existing bounded maintenance
hooks. `update` also supplies an explicit budget and pressure event and can
be used when only the shared resource is active. The pressure flag persists
until changed. Recovery requires two valid pressure-free epochs. A cut
reports committed debt until owners drain and acknowledge. Observations may
include conservative cache charges pending owner reconciliation. Remote
pending and withheld bytes are reported separately from reusable cache credit.
Calls to update, change topology, or read usage serialize with the control
writer and may block. Do not call them under scheduler queue or permit locks.

The `statistics` option defaults to sampled publication of worker metrics.
Detailed mode publishes on each worker maintenance turn and records its
elapsed maintenance time. Disabled mode keeps credit and return diagnostics
and the controller's internal demand samples. Worker live-byte statistics
include remote frees until the owner collects them. Shared extent statistics
are taken independently of the slab and system-fallback counters. The
system fallback reports requested bytes and the minimum usable amount
provided through the allocator contract. Mapped, retained, and free bytes
describe address space and backing capacity. The profile does not infer
resident bytes or external fragmentation from those counters. Internal
fragmentation can be computed as
`(usable_live - requested_live) / requested_live` when requested live
bytes are nonzero.

Pinned workers report their certified placement when they bind. Use
`set_worker_cores` to supply explicit stable physical-core identities.
A missing identity gives the worker a singleton entitlement. A topology
update invalidates affected counter baselines for the next epoch. Pressure
decisions come from the supplied event; extent purge remains under the
extent manager.

## Legacy ordered proposals

This private control-plane function returns proposals in caller-owned slots.
The [fixed cache budget domain](cache-budget.md) uses it at construction with
adaptation disabled to assign immutable grants. The controller does not
resize caches or collect pressure and demand signals from live resources.

Each caller supplies a stable ordered list containing worker and transfer
slots and normalized refill, overflow, backlog and utilization samples in
[0, 1000]. Inputs outside that range are clamped. Their equally weighted
integer mean is the demand score. Demand uses a 1/4 EWMA with rounding down;
the initial demand is caller supplied. Above 600 a slot grows, below 400 it
shrinks, and the intervening hysteresis band leaves it unchanged. Each change
is at most the configured step and requires the configured number of calls
since the last adjustment; the first adjustment follows that same residence
rule. Residence resets only when an adaptive step changes the final grant
compared with the grant under the same hard constraints without that step.
A zero step, fully clipped step, or hard clamp alone does not reset residence.
Pressure always resets it. These constants are experimental, not measured
tuning.

A slot is clamped to its maximum. The budget first reserves each minimum,
capped by its maximum, in stable caller order. If minima exceed the budget,
later slots receive only what remains. Discretionary capacity is then granted in the same order. Subtracting
from the remaining budget avoids overflow. A capacity below its minimum is
raised to the reserved minimum, including in disabled mode; capacities above
the maximum are clamped. These corrections and budget cuts can exceed the
adjustment step. Disabled mode otherwise leaves capacity and adaptive state
unchanged. After pressure clears, the same minimum reservation applies before
optional adaptation resumes; pressure resets residence but retains demand.
Explicit pressure sets all proposals to zero immediately, overriding floors,
EWMA, residence and step bounds. The hard budget and maxima also override
smoothing, including when disabled. RSS targets and OS pressure discovery
are outside this function.

The caller owns and serializes access to slots and samples. Equal-sized spans
are required; a mismatch returns false without changes. The function does not
allocate, block, throw, access clocks or perform I/O. It is intended for
periodic control-plane use, not a hot path.

The private worker heap can take an immutable byte grant. It charges the
whole backing size of each admitted slab before making that slab available,
and refuses a refill that would exceed the grant. This conservative charge
bounds all reusable slots even when a slab also contains live objects. It is
not a measurement of free cache bytes: it includes live objects and internal
fragmentation, and excludes the uncommitted virtual reservation and metadata.
Slab granularity leaves any smaller remainder unusable. Charges remain with
the control across retirement and reclamation; no live address is changed.
A failed directory insertion releases the charge only if restoring protection
succeeds; otherwise the heap is poisoned and retains the charge. The default
grant is unbounded, and no global domain currently provisions these grants.

Adaptive workers collect a bounded prefix of each slab's remote-return list
under its mutex. The exclusive owner processes the detached blocks after
releasing the mutex. They stay outstanding and count toward remote backlog
until the owner transfers them. The owner recycles existing credits and
reserves any additional credits in one transaction for the slab's block size.
A partial grant caches the admitted prefix and leaves the remainder on the
slab's withheld list. Withheld blocks remain subject to the existing reuse
and backing reclamation rules. Retirement and successor maintenance serialize
with collection, so no detached batch outlives its owner.

The worker's bounded pending bitmap indexes slabs with published returns.
Remote publishers set a bit when appending to an empty list. The collector
clears it only when the pending list becomes empty, under that same slab
mutex. A return arriving during detached-batch processing can set the bit
again. The bit describes the pending list, while the outstanding count
keeps the slab alive through processing. Collection advances a round-robin
cursor and bounds both the slabs it visits and the blocks it consumes.
