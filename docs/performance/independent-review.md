# Performance engineering independent review

Fresh verifier sessions checked digest-bound candidates in an isolated
worktree based on `2bc7a70bd19fcd71bb6db39c2439f7f47854be6c`. Review
receipts and correction history are recorded in Beads.

## Measurement foundation

| Check | Verdict | Independently verified evidence |
|---|---|---|
| PERF-AC0 repository audit | PASS | Benchmark inventory, coverage matrix, release and profiling reuse gaps, and approved task dependencies |
| PERF-AC2 hardware capability discovery | PASS | Seven tests and isolated checks for explicit absent and denied cache, thermal, PMU, and cgroup observations |
| PERF-AC1 benchmark profiling | PASS | Native tools, six profiling tests, mixed IBS and cycles event-list reconciliation, unavailable and denied outcomes, and local smoke artifacts |
| PERF-AC17 qualification and scoring | PASS | The scorer reproduced the retained report byte for byte and verified 134 artifact hashes. Nine focused tests passed on the final correction, including delivery of SIGTERM during process creation and cleanup under the measurement lock |

The initial profiling review caught a successful perf exit after one event
was dropped. The corrected receipt reports per-event availability from
retained recording metadata. The initial qualification review found
a plan pinning race, incorrect interrupted-run counts, a missing capability
digest, and missing cancellation coverage. Follow-up review verified
those corrections and found a second cancellation window between process
creation and cleanup registration. The final verifier reproduced that
signal timing and confirmed that the child was killed and reaped while
the measurement lock was still held.

Lead verification ran the Clang native build's CTest suite (119 passed),
the GCC preset's suite (45 passed), and the benchmark Python suite
(195 collected, 28 fixture-dependent skips). The corrected runner also
passed its nine focused tests after the full lead Python run. The local
performance verdict is `INCONCLUSIVE`. See [the archived results](archive/research-results.md).

## Runtime, memory, I/O, and comparative fixtures

| Acceptance checks | Independently verified scope |
|---|---|
| PERF-AC3–5 | Lifecycle fixture and capture checks, saturated SMT placement and replay, memory hierarchy kernels and matched independent chains |
| PERF-AC6–8 | Existing capacity controller replay and budget invariants, current-host pressure and residency evidence, remote-free producer and owner accounting |
| PERF-AC9 | Native queue contention checks, four measured paired comparisons, and exact artifact verification |
| PERF-AC10 | All 22 candidate hashes, 14 deterministic scheduler tests, and 24 hashes for eight passing host placement scenarios. Context-switch ties require the marker to touch an observed running interval. Live kernel trace attribution is `NOT_RUN` after a permission failure |
| PERF-AC11 | All 16 candidate hashes, 49 focused tests passed with 13 native-fixture skips in the isolated review, and 276 archived artifact hashes. Both lookahead contrasts were inconclusive. The raw fixed-policy evidence remains available and the historical executable is unavailable |
| PERF-AC12–13 | Scratch-backed storage and isolated TCP fixtures, completion accounting, cancellation and retention checks, and archived host evidence |
| PERF-AC14 | All eight integrated scenarios across 27 host captures, including the above-LLC analytics case |
| PERF-AC15 | Seven clean opt-in targets, 108 host receipts, and six paired outcomes |
| PERF-AC16 | 15 exact candidate hashes and four focused tests on the corrected builder. Review verified 390 archived digests and reproduced all 12 held-out decisions, including the PGO dependency-chain failure |

The scheduler reviews found an initial acceptance hole for worker
timestamps during off-CPU intervals and a second hole for timestamps
equal to a wakeup while the worker was off CPU. The final review
reproduced both cases and verified their rejection. It also checked
that a valid context-switch tie remains accepted.

Adaptive prefetch failed the existing capture qualification in all
three retained controller attempts. Paired adaptive evaluation remains
`NOT_RUN`. Runtime defaults stayed fixed.

The compiler review found two shared adapter build inputs missing
from the source pin. The corrected builder hashes both, and the
regression test verifies that changing either changes the digest.
The archived campaign retains its original pin scope.

## Final integration

Clean Release builds passed CTest on both checked-in presets, with
45 tests each. The native Linux Clang configuration passed all 119 tests.
The standalone memory credit diagnostic passed its CTest check.

The first combined benchmark verification used the memory reclaim
binary for the top-level pressure tests, which failed 11 assertions.
The suites use distinct bindings after the correction. Set
`SCHED_FLOW_PRESSURE_BINARY` to the `benchmarks/pressure-workloads`
binary and `SCHED_FLOW_RECLAIM_PRESSURE_BINARY` to
`sched-flow-memory-pressure` from the `benchmarks/memory` build.

With the matching fixtures, top-level benchmark discovery passed
265 tests with five capability or fixture skips. The focused scheduler,
memory, compiler, and integrated-arrival suites passed 14, 39, four,
and three tests respectively. AddressSanitizer and UndefinedBehaviorSanitizer
runs passed 21 checks across the memory hierarchy, queue contention,
and scheduler contention executors. The installed runtime archives
used by those instrumented executors were Release builds. These were
correctness checks.

Release-successor discovery exposed collisions with the new SMT
development planner and its tests. The development names now use
the saturated SMT prefix. Existing release modules and test names
retain their original paths.

The pinned C++ formatter passed all 26 changed C++ inputs. Its
edits changed only whitespace. The performance receipts remain
bound to the earlier measured executables.

The final integration review matched all 125 benchmark and documentation
paths in its candidate snapshot and passed 24 focused tests with one
fixture skip. The subsequent capacity-plan import correction passed
the native memory suite. Release-successor discovery passed 393 tests
with 43 fixture-dependent skips.
