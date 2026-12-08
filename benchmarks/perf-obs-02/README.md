# PERF-OBS-02 diagnostic (in progress)

See [REPORT.md](REPORT.md) for the evidence inventory, base call graph,
disassembly notes, and separation of historical results, new checks, model
status, and hypotheses.

This separate development fixture does not feed the release scorer. It calls
the private AVX2 function linked from the same hosted archive as registered
dispatch. The historical `cpu-workloads/lifecycle.cpp` stays unchanged.

The historical comparison in `research-results.md` reported 12 corrected
pairs, 1,310,720 elements per operation, and 128 operations per arm on a
fixed logical CPU. VES/TS throughput was 0.197 (95% interval 0.194–0.202)
and process CPU per completion was 5.076 (4.949–5.188); both gates failed.
The standalone cycle recording has 387 VES and 107 TS samples, including
setup and verification, and cannot attribute those differences to a cause.
No new qualified performance measurements, empirical regression fit, or
parity conclusion exist for this diagnostic. `model.py` is an additive
analysis tool for raw exploratory and held-out JSONL receipts. It reports
excluded rows, feature correlations, QR rank diagnostics, fitted coefficients,
and held-out errors when adequate identifiable input exists. It labels the
fit descriptive rather than causal. Its synthetic unit tests do not count as
measured performance evidence. Each row must include distinct `cohort_id` and
`sample_id` fields and an `analysis_stratum` with the arm, cache protocol,
runtime hook state, binary and compiler flag hashes, CPU mask, topology,
governor, cgroup limits, workload seed, and placement. The analyzer checks
that caller-provided metadata is complete and consistent across the fit, but
does not authenticate those assertions. Current fixture receipts do not carry
that envelope, so they are excluded until an evidence pipeline records and
verifies it. A fitted status from manually relabeled receipts cannot establish
an independent held-out cohort.

At base `b85c813c99dbea19683d7404c73eb74452b619c3`, the historical driver is
`benchmarks/cpu-workloads/lifecycle.cpp:146-175,192-210,256-361`. Registration
and binding validation enter `src/cpu/kernels/kernels.cpp:29-146`; segment
selection and execution are at `:164-221`, with the 4,096-element limit in
`kernels.hpp:52`. Queue publication is in `src/cpu/workers/fabric.cpp:131-210`,
segment commit, settlement and requeue at `:806-879`, and final callback at
`:890-934`. The dispatch sender is `include/sched-flow/cpu.hpp:97-176` and
`sync_wait` is `include/sched-flow/sync_wait.hpp:46-107,145-157`. Memory
reservation is `src/memory/account.cpp:132-244`, materialization `:425-438`,
copy `:305-309`, and release `:396-407`. These line numbers identify the base
revision, before this patch. The registered default is AVX2 split temporal with
scale 1 and bias 1. The old direct and TS `ranges::transform` paths may be
vectorized; their generated code must not be assumed scalar.

Build the product and install it into a temporary prefix using the procedure
in `benchmarks/cpu-workloads/README.md`. Then configure this directory with
`-DCMAKE_PREFIX_PATH=<prefix>` and the same compiler and build type as the
product. Example commands, from the repository root:

```sh
cmake -S benchmarks/perf-obs-02 -B /tmp/perf-obs-02-fixture -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH=/tmp/perf-obs-02-prefix
cmake --build /tmp/perf-obs-02-fixture
PERF_OBS_02_BINARY=/tmp/perf-obs-02-fixture/perf-obs-02 \
  PERF_OBS_02_RUNTIME_COUNTERS=0 \
  taskset -c 0 python3 -B benchmarks/perf-obs-02/test_affine.py
```

Choose a CPU from the effective affinity mask; the managed routes need the
native runtime provider and may return 77 in a restricted sandbox. The command
line is `perf-obs-02 ARM COUNT ELEMENTS SEGMENT_ELEMENTS [INFLIGHT] [--cache warm|cold] [--diagnostic]`. It accepts
`direct-full`, `direct-segmented`, `ts-inline`, `ts-managed`, and
`ves-registered`. Each arm verifies both ping-pong buffers after timing.
Each buffer starts at a checked 64-byte boundary. The caller must have a
singleton effective CPU mask. Before and after measured work, the fixture
enumerates visible process threads and records their masks and the caller's
CPU. It marks the receipt invalid if either snapshot is incomplete, differs,
or contains another CPU. Snapshots do not prove that affinity stayed fixed
between observations. Separate-core and SMT placements are not yet supported.
With no `INFLIGHT` argument, only one operation is outstanding. Specifying
`INFLIGHT` selects a bounded batch of 1 through 16 for the managed TS and VES
arms, using separate ping-pong buffers per slot. The footprint reported in a
batch receipt includes all slots. `max_unreaped` counts started operations
whose completion has not yet been consumed; it does not prove simultaneous
execution or even that all of them were pending at the same instant. In
diagnostic mode, the fixture also computes a conservative overlap lower bound
from the intervals between `start` returning and the completion callback.
Operations completed before `start` returned cannot contribute to that bound.
If the bound does not reach the requested depth, the receipt is invalid; the
bound can understate actual overlap. Primary mode does not timestamp those
intervals; its multi-operation depth receipts are therefore invalid until a
non-instrumented overlap proof is available. Use `--pool N` to hold the allocated and exercised buffer pool constant across
depths (`N` must be at least `INFLIGHT`). Operations rotate through pool slots
in operation order, so a full batch should visit every slot. Compare receipts
for identical `buffer_pool_size` and `combined_buffer_bytes`; the active working
set still depends on concurrency, so equal allocated footprint does not prove
equal cache residency.
`--diagnostic` is supported on managed batches. It captures the monotonic
time just before `start`, the receiver callback time, and the caller's
wait-return time for each successful operation. Completion-thread CPU values
are snapshots, not per-operation CPU intervals. Retry counts include failed
attempts. Diagnostic runs retain timestamps and reasons for failed retries
in preallocated bounded storage; overflow invalidates the receipt. Samples
are preallocated before timing and emitted after drain. Logical latency begins
at the first attempt; the separate submit timestamp is for the final attempt.
To collect internal counters, build a
separate diagnostic product with `-DSCHED_FLOW_PERF_OBS_02=ON` and build this
fixture against its temporary install with `-DPERF_OBS_02_RUNTIME_COUNTERS=ON`.
The product option is off by default. Counter slots are preallocated, assigned
to recording threads without heap allocation, and read after runtime join.
`thread_coverage` includes only threads that recorded an instrumented event;
it is not a census of all runtime threads. Queue counters observe fabric
publication, lease counters observe acquisition/copy and release, and segment
counters observe admission, execution and settlement.
`fabric_notify_one_calls` counts calls to the fabric's `notify_one`, not
confirmed thread wakeups. `wakeups` therefore remains unsupported.
`park_returns` counts returns from the fabric park function. Fabric error
counts cover expired and rejected terminal outcomes, not all errors. In an
instrumented diagnostic build, each sampled operation carries first queue,
eligibility, dispatch, start, end and settlement timestamps, the first actual
kernel-call interval, and lease events observed while the diagnostic context
is attached. The lease events may include failed submission attempts and do
not cover every lease lifetime. The kernel interval covers only the first
segment, and fabric start/end times on TS do not delimit the TS kernel. Full
queue residence, complete lease duration, total kernel time and per-thread CPU
totals remain unsupported. Do not sum overlapping
wall-clock intervals. Primary mode omits timestamp sampling but still
includes completion accounting; observer overhead has not yet been measured,
so neither mode is qualified performance evidence.
When a batch ends after a retry timeout, stop, or error, the fixture drains
started operations and emits an invalid receipt with its failure reason,
completion count, and available retry samples. It reports useful-work
verification as `NOT_RUN` for that partial batch.
The diagnostic product uses a distinct nonrelease toolchain schema and is
rejected by the unchanged release artifact validator. Fixture configuration
checks that its instrumentation option matches the linked product, and every
receipt identifies whether the hooks were compiled into the product.

`overhead.py` contains a proposed observer-overhead protocol and synthetic
protocol tests. Actual cohort execution is **UNSUPPORTED**: matching rebuild
hashes do not yet establish clean-build provenance or the resolved shared-library
identities. The cgroup check records the listed controls and caller ancestry
at snapshots; it does not cover every resource limit, runtime thread, or
change between observations, and it does not reserve a quiet CPU. The driver
can freeze an explicitly unsupported draft from a pinned, rechecked build
record; it refuses to run a cohort. `build_evidence.py --out <new-directory>` can produce a
candidate build record: it runs two fresh builds of each variant, journals each
command and log, hashes tools and resolved libraries, checks source identity
before and after each command, and compares binaries, generated inputs, and
normalized build commands. Native `strace` access is required to record
execve and execveat calls; records can be incomplete, omit implicit kernel-
loaded interpreters, and contain post-execution hashes.
Compiler driver traces are post-build predictions. Its
output requires independent review and does not by itself authorize a cohort.
To recheck a pinned record from the repository root:

```sh
python3 -B benchmarks/perf-obs-02/build_evidence.py \
  --verify <build-evidence.json> --sha256 <independently-authenticated-hash>
```

The verifier checks recorded entries in a trusted local environment; it does
not prove that the recorded library list is complete or that files stayed
unchanged between checks. Its result cannot authorize a cohort.

To freeze a non-authorizing draft from that record, use a CPU in the caller's
allowed mask and a new output directory:

```sh
python3 -B benchmarks/perf-obs-02/overhead.py freeze --cpu <cpu> \
  --out <new-directory> --build-evidence <build-evidence.json> \
  --build-evidence-sha256 <independently-authenticated-hash>
```

The manifest is marked `UNSUPPORTED` and `release_eligible: false`. The
printed hash pins the draft; it does not qualify execution.
No observer-overhead measurements have been collected. The journal
records starts and finishes separately, and analysis distinguishes interrupted,
missing, invalid, and unsupported attempts. The proposed Bonferroni-adjusted
sign intervals cover only its four observer-overhead contrasts and two metrics;
they do not establish parity or qualify the release.
Warm mode reads one float per reported cache line and the last float in each
buffer; cold mode flushes those cache lines once and fences before timing.
The protocol is preparation at the start of the run, not a guarantee of
per-operation cache residency or DRAM traffic. A footprint larger than cache
cannot be assumed resident after warm preparation. Without the option, the
receipt identifies the preparation as `none`.

The ordinary product supports only its existing 4,096-element VES segment.
The private diagnostic build can select shorter segments, up to 4,096
elements, before runtime startup. It keeps the original maximum 4,096-element
admission charge for every segment, so shorter segments are conservatively
charged; this is a diagnostic intervention, not the default policy. Larger
VES segments are unsupported when they would require a larger admission
charge. All arms reject zero-length work, matching the registered contract.

The current fixture is incomplete: it has no primary-run in-flight proof,
complete runtime-internal phase instrumentation, an authorized frozen run
manifest, a qualified experiment driver, or confirmatory receipts. Its timing fields are exploratory
only and must not be used for a parity or release decision. `wall_ns` and
`execution_process_cpu_ns` stop when completion is observed. `process_cpu_ns`
and `drain_inclusive_wall_ns` extend from the same start through runtime
shutdown and join. The post-completion affinity census occurs
before shutdown and is included in the drain-inclusive interval. Its wall time
and caller-thread CPU are reported separately. Do not treat drain-inclusive
CPU or wall time as free of this observer cost; `execution_process_cpu_ns` and
`wall_ns` stop before the census. The CPU interval uses process `getrusage` and
therefore includes every process thread, including runtime threads.
Process CPU uses `getrusage(RUSAGE_SELF)` and includes all process threads;
setup and result verification are outside both intervals. These intervals
overlap and must not be added. Continuous thread placement and migration audits
are not yet available.


`planned_segments` and `planned_logical_bytes` describe requested work.
`actual_segments` and `actual_logical_bytes` are populated only when all
operations completed and both buffers passed reference verification. Logical
bytes count one 4-byte input and one 4-byte output per element; they are not
observed scheduler segment executions or measured memory bus/DRAM traffic:
their basis is verified completions multiplied by configured geometry. The
private runtime segment counter is reported separately as an observed count.
A failed or partial batch reports null for actual work.
