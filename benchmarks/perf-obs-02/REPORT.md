# PERF-OBS-02 diagnostic report

## Historical control

The unchanged historical driver at base `b85c813c99dbea19683d7404c73eb74452b619c3`
is `benchmarks/cpu-workloads/lifecycle.cpp`. Its affine route initializes two
buffers, uses `value + 1.0F` for the TS body at lines 256–273, registers the
default affine manifest for VES at lines 276–286, binds leases at lines
288–309, and dispatches and retries at lines 311–348. The measurement and
verification paths are at lines 349–361. The TS path schedules the transform
and waits; the VES path registers, binds leases, dispatches, and waits.

`research-results.md` reports 12 corrected pairs, 1,310,720 elements per
operation, 128 operations per arm, and one fixed logical CPU. VES/TS
throughput was 0.197 (95% interval 0.194–0.202); process CPU/completion was
5.076 (4.949–5.188). Both gates failed. The standalone cycle recording has
387 VES and 107 TS samples including setup and verification. It does not
attribute the difference to a cause. These values remain historical control
evidence; this patch does not change them.

## Source call graph and matched body

The base call graph is:

1. `lifecycle.cpp:256–361` selects direct, TS, or VES execution.
2. `src/cpu/kernels/kernels.cpp:29–146` validates the registered manifest
   and bindings; `:164–221` selects and invokes the kernel body.
3. `src/cpu/workers/fabric.cpp:131–210` publishes work; `:806–879` commits,
   settles, or requeues segments; `:890–934` publishes completion.
4. `include/sched-flow/cpu.hpp:97–176` implements the dispatch sender;
   `include/sched-flow/sync_wait.hpp:46–107,145–157` waits for completion.
5. `src/memory/account.cpp:132–244` reserves memory, `:305–309` copies,
   `:396–407` releases, and `:425–438` materializes leases.

The diagnostic's `run_segments` at `affine.cpp:165–180` calls the same
compiled `sched_flow::cpu::kernels::affine_avx2` symbol used by registered
dispatch. Direct full, direct segmented, TS inline, and TS managed invoke
that body through the shared callable. VES registration invokes it through
the runtime kernel path. The diagnostic body fixes scale and bias at 1.0,
uses split multiply then add, temporal stores, and 64-byte-aligned buffers.
The kernel implementation at `src/cpu/kernels/affine.hpp` controls MXCSR to
round-to-nearest-even, masks exceptions, preserves subnormal values, handles
tails, and restores the previous MXCSR. The original registered VES segment
limit remains 4,096 elements; requests needing a larger admission charge are
reported unsupported. Diagnostic temporal VES segments may be shortened
while retaining the original conservative admission charge.

## Disassembly

Disassembly was captured from the default and instrumented fixture binaries
with Clang 23.1.5, `-O3 -DNDEBUG -std=c++23`, for the exact
`sched_flow::cpu::kernels::affine_avx2` symbol. The output files are local
evidence under `/tmp`:

- Default binary SHA-256: `e3182937b03bb5d221d479daadf0bebcb90265e1fff28fcf43679367789591e1`.
- Instrumented binary SHA-256: `d7b7b053fc7e569c1928860bb477b31a49c901097e546c8b319289918888eeb1`.
- Default disassembly SHA-256: `317a0beb2811c108a9cc27d8f07e86f44d169b7052df65b116777dee607d6a46`.
- Instrumented disassembly SHA-256: `d2cba4c7677b16a6650518f681d6565be832fabb0bfd89fb69f6941ec96f23c0`.
- Reproduce with `objdump -d --demangle --disassemble='<symbol>' <fixture-binary>`;
  the exact command and symbol are recorded above.

The loop contains separate `vmulps` and `vaddps` instructions, so this AVX2
body is not fused into FMA. It processes 32 bytes per vector iteration,
selects `vmovups` or `vmovntps` according to store mode, handles the tail via
`memcpy`, and executes `sfence` for streaming stores. This is static code
inspection. The matched-route tests pass, but disassembly does not establish
route identity for a performance cohort or report performance. The kernel
object's compile command
also fixes `-fno-fast-math -ffp-contract=off -frounding-math -mavx2
-mno-fma -mno-avx512f`; both product variants use the same flags for
`src/cpu/kernels/avx2.cpp`.

## New measurements and tests

No new performance cohort was measured. Full CTest logs from run16, before
the final Python-only analyzer and report edits, show the managed route
integration tests failing because the runtime provider is unavailable:

- Default: `/tmp/perf-obs-02-final-default-run16.log`, 13/14 CTest tests
  passed; `matched-routes` failed on unsupported provider paths.
- Instrumented: `/tmp/perf-obs-02-final-instrumented-run16.log`, 18/19
  passed; `matched-routes` failed on unsupported provider paths, while
  `runtime-counters` passed.

Focused unit suites passed 12/12 default and 15/15 instrumented at run18.
The model's five synthetic tests passed after run18; they validate analyzer
behavior only. The latest model-only report is
`/tmp/perf-obs-02-model-not-run.json`, status `not_run`, with zero input
receipts. It is not a measured model fit.

The repository's full 118-test CTest suites also ran against default and
instrumented products at run23 inside the restricted sandbox. Each reported
84% passing and 19 failures, including native runtime and I/O startup
refusals with `EPERM`, provider stage 5 errors, and consumers that require
those facilities. The logs are
`/tmp/perf-obs-02-product-default-ctest-run23.log` and
`/tmp/perf-obs-02-product-instrumented-ctest-run23.log`.

Both suites were rerun with native access at run24 and passed 118/118:
`/tmp/perf-obs-02-product-default-ctest-native-run24.log` and
`/tmp/perf-obs-02-product-instrumented-ctest-native-run24.log`. The focused
diagnostic `matched-routes` test passed on both default and instrumented
fixtures, and the instrumented `runtime-counters` test passed, pinned to CPU
0. The first unpinned focused attempt correctly rejected the 16-CPU affinity;
the pinned rerun passed. After adding explicit submit, completion-publication,
and wait-return phase markers, the instrumented product was rebuilt and the
full 118-test suite passed again at run25. Its log is
`/tmp/perf-obs-02-product-instrumented-ctest-native-run25.log`. A review found
that retry completions could be mistaken for final completion publication;
busy and queue-full outcomes are now excluded, and the `existing-observer`
regression forces each retry outcome before successful completion. The full
instrumented diagnostic fixture passed 19/19 after this correction. Its log
is `/tmp/perf-obs-02-instrumented-fixture-run27.log`. These checks verify
route matching and sampled phase ordering; they do not constitute a
performance cohort or observer-overhead measurement.

After adding sampled per-thread CPU accounting, the instrumented diagnostic
fixture passed 19/19 again at run29, and the instrumented product CTest suite
passed 118/118 at run30. Logs are `/tmp/perf-obs-02-instrumented-fixture-run29.log`
and `/tmp/perf-obs-02-product-instrumented-ctest-native-run30.log`.
The final receipt validity field was then added; the instrumented diagnostic
fixture passed 19/19 at run31, recorded in
`/tmp/perf-obs-02-instrumented-fixture-run31.log`.

For the format-corrected candidate, the instrumented product rebuilt
successfully and its pinned CTest suite passed 118/118. Three
topology-dependent tests were skipped by their own conditions. The full log
is `/tmp/perf-obs-02-instrumented-product-ctest-formatfix-cpu0.log`. The
instrumented diagnostic fixture was first attempted with a broad caller mask;
its two managed-route checks rejected that placement. The pinned CPU 0 rerun
passed 19/19, logged at
`/tmp/perf-obs-02-instrumented-fixture-final-cpu0.log`. The fixture binary
SHA-256 remains
`d7b7b053fc7e569c1928860bb477b31a49c901097e546c8b319289918888eeb1`; the
re-captured AVX2 symbol disassembly SHA-256 remains
`d2cba4c7677b16a6650518f681d6565be832fabb0bfd89fb69f6941ec96f23c0`.
Black 25.1.0 and strict clang-wsl checks pass on the candidate files.

## Phase attribution and observer overhead

The opt-in counters are additive and default off. They count submissions,
queue attempts and failures, lease events, dispatch and segment events,
completion, errors, and fabric `notify_one` calls. `wakeups` remains
unsupported because a notification call does not prove a thread woke. Counter
storage is preallocated and merged after drain. Sampled monotonic timestamps
include submit, queue acceptance/eligibility, dispatch, start/end, lease
acquire/release, kernel start/end, completion publication, and wait return.
The queue, lease, and kernel markers cover only the first segment and the
scoped lease events observed for each operation. They can overlap across
operations and must not be summed. Per-thread counters now include CPU time
sampled between diagnostic events; a value is emitted only after two valid
samples, with an explicit validity flag. This omits thread CPU before its
first and after its last diagnostic event, so complete per-thread CPU totals
and all-thread placement continuity remain unsupported. Each sampled thread
interval includes any intervening work on that thread and diagnostic
instrumentation overhead; it is not operation-level CPU attribution. Process
CPU is measured separately with `getrusage` and includes all process threads.
No paired observer-overhead cohort was run.

The current-candidate build evidence and non-authorizing overhead draft
manifest are recorded outside the source tree at
`/tmp/perf-obs-02-build-evidence-final-run33/build-evidence.json` and
`/tmp/perf-obs-02-overhead-frozen-run33/manifest.json`. The build record is
`REQUIRES_INDEPENDENT_REVIEW` with partial exec traces. The manifest is
`UNSUPPORTED`, `release_eligible: false`, and does not authorize a run. It
records a seeded randomized exploratory and held-out pairing plan. Their
SHA-256 values are reported with the run handoff; the build evidence hash is
not independently authenticated.

## Model, interpretation, and hypothesis

The proposed descriptive model is
`process_cpu_ns/completion = A + B*segments + C*elements + D*retries + residual`.
The B input uses verified completions multiplied by configured segment
geometry; it is not an observed segment-execution counter. The analyzer
requires separately labeled exploratory and held-out cohorts, unique sample
IDs, and a common analysis stratum. Those fields are caller-provided and not
authenticated; current raw receipts do not include the required envelope.
Therefore this report has no fitted coefficients, collinearity result, or
held-out error. A, B, and any residual are not causal attribution.

The hypothesis to test is that lifecycle and coordination costs increase as
segments per operation increase, while useful-work cost follows elements.
This remains a hypothesis. The current evidence does not justify optimizing
the default policy or claiming parity. No production policy was changed.

## Gate and experiment status

The unchanged `python3 -B benchmarks/release_preflight.py preflight` reports
`blocked`, `authorizes_run: false`, and `measured: false`. It lacks externally
recorded freeze, paired-cohort commitment, and quiet-slot pins; release
qualification remains open. The diagnostic manifest is explicitly
`UNSUPPORTED` and nonrelease. No new diagnostic result can confer `PASS`.

The unchanged preflight was rerun at run26; its receipt is
`/tmp/perf-obs-02-release-preflight-final-run26.json`. It remains blocked,
with no external freeze, cohort, or quiet-slot pins and no qualified sample
allowances for the listed release families. The preflight scorer and release
manifest were not changed.

Separate-core and SMT placements, at least 16 fresh confirmatory pairs,
observer-overhead pairs, `perf stat` counters, complete phase attribution,
and the held-out model cohort remain unrun. The task's proposed parity target
has not been evaluated. Do not claim parity or change the default policy.
