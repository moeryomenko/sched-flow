# Experimental capacity controller

This private control-plane function returns proposals in caller-owned slots;
it does not resize or reclaim caches, publish snapshots, gather signals, or
change allocation behavior. It is not connected to the allocator. A future
integration must enforce the budget on actual caches and coordinate reductions
with their owners. No adaptive policy is enabled by default.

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
