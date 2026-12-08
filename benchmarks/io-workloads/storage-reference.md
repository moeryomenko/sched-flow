# Hardware-backed storage reference

The standalone I/O workload build includes `sched-flow-storage-reference`
linked against the liburing version selected by the installed package.
This development reference exercises a block-backed regular filesystem.
The existing FILE replay retains its isolated memfd fixture.

Supply a dedicated scratch directory on an approved local filesystem.
The executable uses the open directory's device identity and checks its
mapping in sysfs. It creates an unlinked regular file with
`O_TMPFILE` and verifies file type, filesystem identity, and zero links.
A path to an existing regular file or a raw device cannot be used. The
fixture bounds the total allocated file extent to 1 GiB and releases it
when the descriptor closes.

```sh
flock /tmp/sched-flow-performance.lock /path/to/sched-flow-storage-reference \
  /path/to/scratch buffered sequential read 4096 4 128
flock /tmp/sched-flow-performance.lock /path/to/sched-flow-storage-reference \
  /path/to/scratch direct random mixed 4096 16 128
```

The supported block sizes are 4 KiB, 16 KiB, 64 KiB, and 1 MiB. Queue depth
is configurable from 1 to 128. Mixed traffic reads even-indexed blocks and
writes odd-indexed blocks. Random order uses a deterministic permutation.
The fixture checks every read and verifies the final contents of every
block, including unique block markers. Buffered reads may be served from
the page cache. Direct I/O has no buffered fallback. An unsupported
filesystem, direct alignment, or io_uring capability exits 77.

The measured interval sums submission-and-reaping windows for successive
batches, excluding payload initialization and verification. The JSON
record has completed bytes, completed reads and writes, elapsed
nanoseconds, submit calls, observed CQ occupancy, and maximum batch
submission-to-observed-CQE time. That latency includes submission
preparation and userspace observation delay. The final flush is outside
the timed windows. This reference does not measure receiver delivery or
durability latency.

Use `--fixed-files` and `--fixed-buffers` to register the scratch file
and buffers. `--cq-batch N` limits the number of CQEs reaped together,
from one through the queue depth. Each submission batch is drained before
the next starts. `--sqpoll` or `--iopoll` requests a distinct ring mode.
IOPOLL requires direct I/O. Unsupported setup, registration, or polled
device I/O reports exit 77 with a reason, without falling back.

The raw receipt includes IOPS, bytes per second, submit-reap thread CPU
time, sampled SQ and CQ occupancy, and submission and completion batch
counts. Submit calls are liburing calls and do not count syscalls.
For diagnostic captures, `--phase-counters` records raw counters over
the submitting thread's timed windows. Counter enable and disable operations
introduce measurement overhead. In SQPOLL mode the submitting-thread
scope excludes the kernel polling worker.

The native tests use a configured scratch directory and run under the
host measurement lock.

```sh
SCHED_FLOW_STORAGE_REFERENCE=/path/to/sched-flow-storage-reference \
SCHED_FLOW_STORAGE_SCRATCH=/path/to/scratch \
  flock /tmp/sched-flow-performance.lock python3 -B -m unittest discover \
    -s benchmarks -p test_storage_reference.py
```

## Managed FILE pipeline on scratch storage

The existing FILE replay also accepts an explicit `--hardware-scratch`
directory on its `fixed` fixture. It uses two independently opened
anonymous buffered files on the verified block-backed filesystem and
flushes initialization before replay. The existing managed runtime,
read–transform–write ownership, bounded arenas, producer schedule and
readback checks apply. The capture records `storage_device` and the
distinct `hardware-buffered` arm. The isolated backend validator rejects
this arm.

```sh
python3 -B benchmarks/io-workloads/replay.py generate file > file-ledger.json
flock /tmp/sched-flow-performance.lock python3 -B \
  benchmarks/io-workloads/replay.py replay file-ledger.json \
  /path/to/sched-flow-io-workloads fixed --cpu "$cpu" \
  --hardware-scratch /path/to/scratch
```

The managed fixture has one active flow and 4 KiB aligned arena blocks.
The raw reference and managed pipeline currently use different useful
work and queue semantics. The two captures do not establish a performance
ranking. Set `SCHED_FLOW_IO_WORKLOADS_BINARY` alongside the storage test
variables to exercise the hardware-backed managed path.

## Paired storage profile comparison

Freeze a JSON design and record its SHA-256 before execution. Use
`ordinary`, `registered`, `sqpoll`, or `iopoll` for the two profile names.
The registered profile changes both file and buffer registration. The
runner uses random block order with a distinct effective schedule for
qualification and for each evaluation pair.

```json
{
  "schema_version": 1,
  "binary_sha256": "<storage reference binary digest>",
  "io": "direct",
  "direction": "mixed",
  "block_bytes": 4096,
  "queue_depth": 16,
  "operations": 128,
  "seed": 115,
  "repetitions": 16,
  "fixed": "ordinary",
  "candidate": "registered"
}
```

```sh
python3 -B benchmarks/io-workloads/storage_pair.py design.json \
  /path/to/sched-flow-storage-reference /path/to/scratch \
  --design-sha256 "$design_sha256" --mode measurement --out /path/to/evidence
```

The runner holds the shared measurement lock for both cohorts. It checks
device, geometry, access order, requested ring mode, and completed bytes
for each capture. It serializes fresh processes and alternates arm order
during evaluation. The report uses the existing exact paired sign interval
against a 0.98 minimum submit-reap throughput ratio and retains each capture
and its hash. The measured scope excludes per-run setup, teardown,
verification, registration, and filesystem flushes.

Use the paired runner's `--mode diagnostic` for one unscored capture per
arm. The report keeps raw counter fields and normalizes available events
by completed operations and transferred bytes in the submit-reap scope.
An unavailable counter carries its reason. These captures leave
statistical evaluation `NOT_RUN`.

The raw executable's `--cancel-probe` option issues a read and a separate
cancel request after the timed workload and readback. It waits for both
CQEs before the buffer can be released. The receipt records request and
target dispositions and their observation times relative to cancellation
submission. A completed read with a missed cancellation is reported as a
race outcome, with byte verification of the read. The probe does not
enter throughput accounting and is rejected by the paired scorer.
