# Buffered FILE and ordinary TCP development workloads

The Linux-only adapter consumes the installed `sched-flow` package. It runs
two bounded §35.6 workload families and emits development evidence for the
observable §33 boundaries. The ledgers use their own `native-io-dev` split.
No release comparisons, calibration thresholds or held-out inputs are used.

## Reproduce

Use an x86-64 Linux host with usable ordinary io_uring, an AVX2-capable
allowed CPU, CMake 4.4 or newer, and the installed liburing version explicitly
selected below. The native process pins itself to `cpu`; its producer and
context threads inherit that affinity. Each replay starts a fresh process.

```bash
cpu=4  # Choose a CPU in your allowed affinity list.
cmake --preset gcc -B build/io-product -DBUILD_TESTING=OFF \
  -DSCHED_FLOW_BUILD_URING=ON \
  -DSCHED_FLOW_LIBURING_VERSION="$(pkg-config --modversion liburing)"
cmake --build build/io-product --parallel 4
cmake --install build/io-product --prefix "$PWD/build/io-prefix"
cmake -S benchmarks/io-workloads -B build/io-adapter -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$PWD/build/io-prefix"
cmake --build build/io-adapter

runner=benchmarks/io-workloads/replay.py
binary=build/io-adapter/sched-flow-io-workloads
python3 -B "$runner" generate file > build/io-adapter/file.json
python3 -B "$runner" generate tcp > build/io-adapter/tcp.json
python3 -B "$runner" replay build/io-adapter/file.json "$binary" fixed --cpu "$cpu" \
  > build/io-adapter/file-fixed.json
python3 -B "$runner" replay build/io-adapter/file.json "$binary" repeat --cpu "$cpu" \
  > build/io-adapter/file-repeat.json
python3 -B "$runner" replay build/io-adapter/tcp.json "$binary" one-shot --cpu "$cpu" \
  > build/io-adapter/tcp-one-shot.json
python3 -B "$runner" replay build/io-adapter/tcp.json "$binary" multishot --cpu "$cpu" \
  > build/io-adapter/tcp-multishot.json
python3 -B -m unittest discover -s benchmarks
```

For a burst ledger, add `--count 64 --spacing-ns 0` to `generate` and run the
same pair of arms against that ledger. For FILE expiry, generate a ledger with
`--deadline-ns 1`; already overdue offers still reaching the product should
report deadline expiry and preserve the sentinel sink bytes.

The FILE `fixed`/`repeat` pair is an A/A check of the same installed runtime
and fixed resources: the managed affine pipeline exposes no selected policy
contrast in this fixture. The TCP pair requests ordinary `one-shot` or
ordinary `multishot` and reports the context's actual profile plus fallback.
A fallback run cannot represent a multishot arm. None of these runs
qualifies a profile or supports a comparative latency claim.

## Scope and accounting

- Both workloads schedule at most 64 contiguous IDs before execution. The
  producer sleeps to absolute times and never waits for a preceding result
  before offering the next ID. The common cutoff is at most five seconds;
  the native runner uses a two-second drain allowance for drive and wait
  checks. A last drive turn, callback tail or teardown may finish after a
  wait limit. The wrapper has a 15-second process timeout. Only ordinary
  process-owned I/O runs: no
  external addresses, physical devices, raw block I/O or hardware receive.
- FILE uses two anonymous, pre-sized buffered regular `memfd` files, at most
  512 KiB combined. One mailbox slot covers both waiting intake and the
  active pipeline; a busy slot rejects the independent offer immediately.
  At most four fixture descriptors coexist, plus runtime-internal
  descriptors. The runtime sees two aligned 4 KiB arenas with an 8 KiB root
  cap and one active read → AVX2 `2*x+1` → write → close flow. Positions
  are unique by ledger ID. Source and expected result are exactly
  representable binary32 values.
- FILE reports the producer attempt, sender start, runtime acceptance,
  dependency/dispatch, native commit and result, CPU execution, callback
  retirement when present, and logical close stage. Accepted descriptor
  ownership belongs to the runtime; both closure checks run after receiver
  invocation before opening anything else. Runtime reference release,
  application output lease return, join, arena reclamation and validated
  positional sink readback are separate observations. Readback checks
  transformed bytes or the original sentinel wherever effects are known.
  The reported retained peak is the exact serialized root sample at full
  reservation. Memfd reads and writes measure buffered memory-backed I/O;
  native commit-to-result includes queueing and observation delay. This
  fixture does not test storage durability.
- TCP opens a single persistent stream from a loopback-only listener at an
  ephemeral port and verifies that the accepted peer belongs to the
  process. At most 64 fixed-length 257-byte frames are written by a
  nonblocking POSIX producer, with no retries. A transient no-effect
  rejection is recorded; a short/ambiguous send invalidates the run.
  Confirmed local send return and validated application frame delivery are
  separate; a fast receiver can observe a frame before the `send` call
  returns. Framing validates IDs, order and all bytes independent of TCP
  chunk boundaries. The frame length does not divide the provider's 4 KiB
  receive extent, so a full burst chunk crosses frame boundaries. The
  provider has eight 4 KiB ordinary entries and up
  to two queued results; the application owns at most two chunks at a
  time. The first chunk survives stream close and context retirement, and
  its bytes are checked again before returning that lease. Half-close
  causes EOF, which is checked again before explicit stream close.
- NET does not expose per-CQE timestamps or cancel acknowledgements through
  this public adapter. `next`/close callbacks, context retirement and
  application lease return are observable; kernel buffer retirement is
  not timestamped separately. TCP ledger deadlines classify observed
  delivery, and do not cancel individual frames. FILE output completion
  at cutoff is distinct from later verification by readback.
- Capture keeps one row per scheduled ID, validates terminal timestamps
  against observed EOF or FILE shutdown boundaries, and separates
  overdue/missing work at cutoff from late drain results. It checks FILE
  trace, readback and arena accounting, and reconciles TCP backend,
  accepted frames, chunk extents and application leases. The native TCP
  parser checks payload bytes; the receipt contains byte counts and
  timestamps, with no payload bytes or separate native retirement clock.
  The wrapper reports latency distributions and rates. A corrupt
  capture, trace loss, timeout or integrity failure exits nonzero rather
  than dropping rows from a reported success. CPU time, faults and peak
  RSS are process-lifetime observations before the end of serialization,
  including setup, validation and teardown; they are not per-role costs
  or exact resident payload. The shared descriptive helper suppresses
  p99 below 10,000 observations. The wrapper records both ledger and binary
  SHA-256; keep the installed package's `features.json` and `toolchain.json`
  with development captures when retaining build provenance.

## TCP loopback research frame profiles

Use the existing TCP ledger and receiver paths with a 64-byte small message
or a 16 KiB streaming frame. The latter spans multiple provider buffers.
Run each requested backend separately and check the reported actual backend.

```sh
python3 -B benchmarks/io-workloads/replay.py generate tcp \
  --count 4 --spacing-ns 8000000 > tcp-research.json
flock /tmp/sched-flow-performance.lock python3 -B \
  benchmarks/io-workloads/replay.py replay tcp-research.json "$binary" \
  multishot --cpu "$cpu" --research-frame-bytes 16384
```

These captures have an explicit IPv4 loopback research scope and use the
same byte, frame order, EOF, and lease checks as the default replay. The
existing capture validator uses the default 257-byte frame size, so the
research profile cannot enter it as a legacy capture. Each offer still
makes a bounded nonblocking send attempt. A partial write invalidates the
run because its committed prefix would otherwise corrupt frame boundaries.

Add `--cancel-probe` to an explicit TCP research frame profile to attach
a receive before the producer starts. The context drives the pending
receive, requests stop, and records the consumer callback delay. The
same stream must subsequently receive all expected frames and drain.
This reports sender cancellation and stream recovery. It does not expose
the native cancel CQE or claim kernel cancellation latency.

### Concurrent loopback cohort

The research cohort runner starts up to eight independent listener and
connection processes with a shared scheduled monotonic origin. It checks
each connection through the native replay validator, excludes unexpected
backend fallbacks, and retains per-connection captures and digests.
Choose allowed CPUs explicitly and use a distinct effective seed for each
connection with a common ledger cutoff.

```json
{
  "schema_version": 1,
  "binary_sha256": "<replay binary digest>",
  "backend": "multishot",
  "frame_bytes": 16384,
  "connections": [
    {"cpu": 0, "ledger": "first.json", "sha256": "<first ledger digest>"},
    {"cpu": 1, "ledger": "second.json", "sha256": "<second ledger digest>"}
  ]
}
```

```sh
python3 -B benchmarks/io-workloads/tcp_cohort.py cohort.json "$binary" \
  --design-sha256 "$cohort_sha256" --out /path/to/evidence
```

The runner holds the shared measurement lock across the cohort. Its
activity envelope runs from first attempted frame to last verified
in-window delivery per connection. It reports the intersection of those
envelopes, which can include periods without traffic. Fairness uses Jain's
index over on-time completions divided by offered frames per connection.
The report describes loopback qualification with a separate listener per
connection. It carries no shared-listener, physical-NIC, or statistical
performance verdict.

### Paused receive and burst drain

A research run can pause receive attachment until a time inside the ledger
window. The producer still follows the frozen arrival schedule with its
bounded socket send buffer. A send that commits no bytes can be rejected.
A send that commits a prefix must complete the remaining bytes before
the producer advances to the next offer. The producer uses bounded poll
retries, and the ledger retains scheduled arrivals even when the producer
falls behind. The reader verifies each completed frame and the drain.

```sh
python3 -B benchmarks/io-workloads/replay.py generate tcp --count 64 \
  --spacing-ns 0 --window-ns 150000000 --deadline-ns 100000000 > burst.json
flock /tmp/sched-flow-performance.lock python3 -B \
  benchmarks/io-workloads/replay.py replay burst.json "$binary" \
  one-shot --cpu "$cpu" --research-frame-bytes 16384 \
  --receive-pause-ns 50000000
```

The receipt records actual resume time, partial sends completed and blocked
retries. The validator reconciles the aggregate retry counts with the
per-offer partial prefixes and verifies that receives were attached only
after the pause. The original profiles retain their single-attempt send
contract. A paused run that never experiences a partial send or a blocked
retry does not establish that the producer was backpressured.

### Connection lifecycle and profiling

A research ledger with `--count 1` opens a connection for one message and
then drains it. Reported setup intervals end at accept, stream readiness,
and close callback. Setup starts before listener creation. The close
interval includes the scheduled workload lead-in.

For a diagnostic cohort, add `profiler_sha256` to the frozen design and
pass `--profiler /path/to/sched-flow-perf-counter` to `tcp_cohort.py`.
The runner retains the raw counter artifacts and reports scaled counters
per verified frame and per byte through drain. The interval covers the
whole native subprocess and inherited tasks, including socket setup,
producer work and teardown. It does not isolate send, receive or kernel
completion costs. Diagnostic captures carry no statistical verdict.

### Paired loopback comparison

Use the concurrent cohort design with an even `repetitions` count from
6 to 32. The paired command selects one-shot and multishot. It uses
distinct effective frame seeds across slots and the same ledger in each
arm of a pair. An optional `receive_pause_ns` applies the same bounded
backpressure schedule to both arms.

```sh
python3 -B benchmarks/io-workloads/tcp_pair.py paired-design.json "$binary" \
  --design-sha256 "$design_sha256" --mode measurement --out /path/to/evidence
```

Qualification uses the initial seed set. Fresh evaluation cohorts execute
in alternating arm order under one host lock. The report uses the existing
paired scorer's exact intervals for on-time goodput and deadline failure
fractions, overall and for each connection. A failing connection gate
fails the comparison even if the aggregate passes. The bounded
per-process frame count is insufficient for extreme latency percentiles.

### Registered direct accept and zero-copy-requested send

These live-capability probes use a private loopback listener and are
separate from the replay and paired scorer. The direct-accept probe
prequeues two peers on one listener, collects a finite multishot batch
into registered file slots, closes the listener, and verifies both
registered sockets by payload before draining the context.

```sh
flock /tmp/sched-flow-performance.lock "$binary" tcp direct-accept-probe "$cpu"
flock /tmp/sched-flow-performance.lock "$binary" tcp zero-copy-probe "$cpu"
```

The send probe requests the installed development SEND_ZC profile. It
keeps borrowed bytes valid through terminal callback, overwrites the
sender buffer after callback, and verifies the peer still receives the
original payload. It reports callback latency and verification, not
actual copy avoidance or native notification latency. Unsupported
startup or profile selection produces a diagnostic `UNSUPPORTED`
receipt and exits 77. The ordinary receiver profiles use the installed
provider's buffer-ring and lease machinery. Network polling modes are
unavailable through this public development fixture. Physical receive
experiments require their own interface and device evidence.
