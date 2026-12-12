# Native comparison input freeze

The [manifest](release-manifest.json) registers the nine §35.6 workload
families against the frozen [comparison rules](release-methodology.md#measurement-and-decisions).
It registers the accepted fixtures and their actual development options.
`plan` joins the manifest to the accepted sample planner: it reports the
per-class allowances, block budgets, geometries and unsupported cases.
The matrix is **blocked for release**. Allowances are planning inputs;
only actual qualified populations can support a tail claim.

The design spec requires evaluation across all nine families against a
simpler fixed baseline, with the observations in §§33 and 35.6. The frozen
methodology supplies this project's comparison and sample rules. Its exact bytes
are preserved from `benchmarks/README.md` at commit `b21016c` and pinned by
the manifest; the current [benchmark guide](README.md) can evolve separately.
The specific
native arms, Linux build profile, proposed placement and reservation, and
the custody procedure below are BENCH design choices pending approval.
They do not extend the design spec or authorize work on that host.

The native block audit supports the scan admission, FILE mailbox, cancel
retirement-order, memory page-release and shutdown wait controls. Chase
(including affine/chase) and mixed TS/VES compare demand and next prefetch.
Ordinary TCP compares effective one-shot and multishot and excludes fallback.
The bounded integrated SMT trial observes one versus two physical-core permits
through a separate adapter. Saturated SMT's release block geometry remains open.

## Reproduce the dry-run

From a clean candidate checkout, use the named Arch Linux x86-64 GCC
profile: Python 3.10+, CMake 4.4+, Ninja, GNU `readelf`, glibc `ldconfig`,
and liburing 2.15. The build helper takes a fresh destination below an
ignored or private directory. It builds from a Git archive of the exact
commit, installs into a relocated prefix, and embeds each target's role
and build binding during linking. It does not replay workloads:

```sh
out="$PWD/build/bench-freeze-dev"
input="$PWD/.agent/tasks/sched-flow-0o5.53.5/input"
preflight=benchmarks/release_preflight.py
mkdir -p "$(dirname "$out")"
python3 -B "$preflight" build-fixture "$out" --parallel 3

package="$out/prefix/lib/cmake/sched-flow"

# Shared objects below are the locations for the named Arch x86-64 tuple.
python3 -B "$preflight" freeze-receipt \
  "sched-flow-scan=$out/scan/sched-flow-scan" \
  "sched-flow-cpu-workloads=$out/cpu-workloads/sched-flow-cpu-workloads" \
  "sched-flow-smt-replay=$out/cpu-workloads/sched-flow-smt-replay" \
  "sched-flow-io-workloads=$out/io-workloads/sched-flow-io-workloads" \
  "sched-flow-pressure=$out/pressure-workloads/sched-flow-pressure" \
  "features.json=$package/features.json" "toolchain.json=$package/toolchain.json" \
  "build-record=$out/build-record.json" "frozen-spec=$input/sched_flow.spec.md" \
  "liburing=/usr/lib/liburing.so.2" "libc.so.6=/usr/lib/libc.so.6" \
  "libm.so.6=/usr/lib/libm.so.6" "libgcc_s.so.1=/usr/lib/libgcc_s.so.1" \
  "libstdc++.so.6=/usr/lib/libstdc++.so.6" \
  "ld-linux-x86-64.so.2=/usr/lib/ld-linux-x86-64.so.2" > "$out/freeze.json"
python3 -B "$preflight" plan > "$out/plan.json"
python3 -B "$preflight" development-ledger chase --case chase/warm/fits-llc \
  > "$out/development.json"
freeze_pin=$(sha256sum "$out/freeze.json" | cut -d ' ' -f 1)
dev_pin=$(sha256sum "$out/development.json" | cut -d ' ' -f 1)
python3 -B "$preflight" preflight --development --family chase --case chase/warm/fits-llc \
  --freeze "$out/freeze.json" --freeze-pin "$freeze_pin" \
  --ledger "$out/development.json" --ledger-pin "$dev_pin"
python3 -B "$preflight" preflight   # Expected exit 2 with missing gates.
```

In the positive check, exit 0 means the development ledger, available
arm options, topology and artifacts were checked. `development_argv`
contains one-block CLI arguments only where the accepted CLI permits the
extent. An above-LLC plan reports why no bounded development command was emitted.
To recheck one already captured development block per arm, supply
`--fixed-arm` and `--candidate-arm` with their corresponding `-pin`
arguments. Preflight matches each block to the pinned binary, ledger and
requested controls, rederives native evidence, and requires the registered
effective contrast. It reports the accepted whole-arm descriptor and
commitment for that one development block. The descriptor identifies the
input and settings. It supplies neither a complete score plan nor
a qualified population.

For the bounded integrated SMT trial use `preflight --development --family
saturated-smt` with the same freeze and pin, without a development ledger.
Preflight lists the standalone replay arguments. Supply an existing
`--smt-pair` with `--smt-pair-pin` to recheck the sibling, permit, workload
and build evidence. These eight-offer arms are a development control.
There is no release block geometry for this family.
The preflight does not
start the native binary, create sockets or rings, allocate pressure pages,
modify the host or report a measurement. It cannot grant an authorization.
The SHA-256 from the same directory is suitable for the **development**
check above; release pins come from the lab owner and custodian via an
independent channel. Both `freeze-receipt` and `preflight` inspect artifact
bytes statically. They reconcile the clean Git source and structured build
record with installed archive and manifest hashes, supported feature and
toolchain declarations, x86-64 PIE roles, build IDs, ELF interpreter, and
library SONAMEs and dependency closure. They compare the pinned libraries
with the named glibc loader layout/cache and reject search overrides.
Neither command uses `ldd`, calls the loader on an artifact, or executes
an adapter. This is a consistency check, not a way to authenticate a
self-issued receipt or prove that hostile binaries lack forged metadata.
Keep the checked build directory and pinned system files stable; the check
is a snapshot, not an execution-time lock.

Generate negative checks with a copy of the build directory (preserving
its layout). Substitute an executable text file or exchange two real
adapter binaries under the original basenames. Regenerate outer pins for
the negative control only: the internal role and build checks should
still reject both.

## Accepted offline interfaces and custody boundary

- [Sample planner and block audit](sample-workloads/README.md): bounded
  episodes reset inside a pair and do not count as independent repeats.
  The block audit consumes NDJSON and retains late drain, explicit missing
  observations and effective settings. The scan parser can validate its
  input with `--validate-input` without allocating or doing any work.
- [Paired scorer](paired-score/README.md): reads a pinned one-case
  `paired-score-plan-v1` and `paired-score-receipts-v1` index. Its
  `native-blocks` adapter streams and re-audits complete NDJSON arms with an
  independently pinned whole-arm descriptor. That interface is available
  for compatible captures. Development preflight only checks the submitted
  bounded evidence and does not run the scorer or qualify a population.
- [Custodian handoff](cohort-handoff/README.md): the synthetic-only CLI
  claims an opaque plan once in a private store, preserves attempt order
  on interruption and cannot reissue a consumed attempt.
  `dispatch-fake` supplies synthetic blocks in process to exercise the
  scorer interface. Real dispatch requires its own approved boundary.
  The parent commitment format is separate from the mock handoff schema.

The split keys, external pin delivery and reservation record are proposed
operating procedures. The offline tool refuses `commitments`,
`prepare-calibration` and `open-held-out` before accessing keys or writing
outputs. A future custodian must agree to fresh, separate effective
inputs (different seeds do not vary the current memory or shutdown work
within a cell), authenticate the final manifest and clean build pins,
bind an approved reservation, and control single-use real handoff before
replay. Prior FILE and development inputs cannot supply a fresh cohort.
Separately authorized calibration must establish the operating points
before the final freeze. Keep authorization separate from a successful
hash or mock check.

## Run order and decisions for an authorized evaluation

- One lease of the lab resources at a time, never concurrent case
  execution. Follow manifest row, case and load order; for each cell run
  matched sequences of fresh processes. Both arms use the same immutable ledgers,
  fixture setup, resource envelopes, requested load and observation
  cutoff. Alternate which arm goes first between pairs. Reset processes,
  files, mappings, connection state and prescribed cache preparation
  between arms. Keep cutoff fixed and report later drain separately.
- The parent proposes sixteen independent qualified pairs per cell and
  two reserves, one per order. The sample planner's five-pair minimum is
  design metadata, not this repeat target. The scorer allows same-order
  replacement only after both arms are matched and capture quality fails
  on trace loss, unsubmitted offers or lag. Publish
  the original rows and reasons; do not replace an adverse result, a
  missed objective, or a correctness violation as noise. A missing class,
  invalid budget or insufficient qualified pairs leaves its gate
  inconclusive, and never drops a workload from the matrix.
- Apply all numeric and correctness guardrails in the frozen methodology,
  including no trace loss or unsubmitted offers, producer-lag p99 at most
  250 µs, no lost/duplicated disposition, bounded drain, effects, and
  applicable minimum-work progress. Keep at least 10,000 observations per
  reported completed p99 population. No pooling different classes, arms,
  load points, phases, or unqualified processes to reach a percentile.
  The accepted block recipe has planned per-arm allowances; block audit
  and scoring still need a validated bridge and actual observations. Keep any ratio
  with an undefined/zero baseline inconclusive; this manifest introduces
  no absolute substitute budgets.
- Use nearest-rank percentiles. Estimate paired differences (fractions or
  ages) or candidate/fixed ratios (positive-baseline metrics) at the pair
  level. The scorer uses its documented exact two-sided median sign
  interval; at 16 valid independent pairs the endpoints are the fourth
  and thirteenth ordered effects. These are not simultaneous familywise
  bounds across all guardrails. Check dependence and stable conditions.
  An interval crossing its decision boundary is inconclusive. Targets and companion guards
  both apply; passing one class cannot offset a regression in another.
- Keep intended arrivals, observed attempts and authoritative disposition,
  effect and retirement timelines distinct. Publish offered and submitted
  rates, all-offer and accepted-only deadline results, rejected/expired and
  unfinished counts and ages, completion/goodput, CPU and retention/RSS,
  stage distributions and missing telemetry by class. A capability
  fallback is not the selected arm. Where applicable, the standalone
  sibling control checks placement, foreground coverage and ≥80% sibling
  occupancy. Report its realized external work separately from
  managed permits. Modeled line charges are not measured traffic.

## Proposed lab resources still requiring approval

The proposed envelope is the named Ryzen 7800X3D Linux/liburing tuple
with exclusive sibling pairs `(0,8)` and `(1,9)`, one benchmark at a time,
ordinary io_uring and AVX2/CLFLUSH. Reserve a bounded quiet window with
consistent frequency, thermal and NUMA conditions; the lab owner
records these, interference and any kernel workers separately. Affinity
does not attest host silence. Delegate a non-root private cgroup with an
isolated CPU partition, 512 MiB hard memory limit and no swap; no host-wide
pressure, drop-caches operation or device access is required. Provide
512 MiB private mode-`0700` scratch space with a bound enforced by the lab
owner, anonymous regular FILE inputs (≤512 KiB per process), and a
private IPv4-loopback-only namespace for one process-owned ephemeral TCP
connection at a time. Qualify effective ordinary multishot there.
PMU, RSS, reclaim and compaction samples are distinct: ask for optional
PMU access only for the chosen counters, record enabled/running time, and
mark any unavailable measurement. No `.50` dependency is part of this
fixture. The final time reservation depends on the still-missing
qualified sample design; the current short adapter timeouts are process
backstops, not a basis for a release-scale reservation.
