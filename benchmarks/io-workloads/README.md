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
