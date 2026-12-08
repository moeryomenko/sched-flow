# Local paired research experiments

The research runner uses the native CPU fixture and the existing
`paired-score-plan-v1` and `paired-score-receipts-v1` interfaces. It reports
local research evidence. Release eligibility and thresholds remain governed
by the release scorer and its existing requirements.

Use a quiet host, a stable environment and the same absolute lock path
across checkouts. The default `/tmp/sched-flow-performance.lock` coordinates
participants with a common filesystem namespace and access to that inode.
For multiple users or mount namespaces, provision an owner-controlled
location shared by all participants and pass it with `--lock`. Leave the
lock file in place between runs. Its device and inode are recorded. Schedule
builds, other benchmarks and other heavy workloads outside the run.

## Reproduce the local baseline

Run from the repository root with the supported liburing version available
and io_uring enabled for the running kernel.

```sh
lab=$(mktemp -d)
cmake --preset clang -B "$lab/product" -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF -DSCHED_FLOW_BUILD_URING=ON \
  -DSCHED_FLOW_LIBURING_VERSION="$(pkg-config --modversion liburing)"
cmake --build "$lab/product" --parallel 3
cmake --install "$lab/product" --prefix "$lab/prefix"
cmake -S benchmarks/cpu-workloads -B "$lab/cpu" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_PREFIX_PATH="$lab/prefix"
cmake --build "$lab/cpu" --parallel 3
pin=$(python3 -B benchmarks/paired-score/research_baseline.py \
  "$lab/cpu/sched-flow-cpu-workloads" "$lab/design" \
  --compiler-record "$lab/prefix/lib/cmake/sched-flow/toolchain.json")
python3 -B benchmarks/paired-score/research.py "$lab/design/config.json" \
  --config-sha256 "$pin" --mode measurement --out "$lab/evidence"
```

Record the configuration pin independently before starting the runner. The
generator chooses the first permitted CPU and first permitted separate
physical core from the existing fixture topology routine. Both arms use the
same binary and deterministic matched input at each evaluation slot. The
baseline uses demand-only prefetch and the comparison arm uses the existing
next-address policy. It exercises measurement and guardrails at one load.
A successful outcome would apply only to that case.

## Modes and evidence

- `qualification` checks the preregistered calibration slot with the
  existing replay reconciler and scorer adapter. A second execution warms
  the workload and verifies the calibration slot again. The calibration
  seed and effective workload must be disjoint from all evaluation inputs.
- `measurement` includes qualification and calibration. It preserves the
  original pinned configuration, runs each evaluation arm in a fresh
  process in the alternating plan order, and calls the existing offline
  scorer with the independently bound plan. Required replay and process
  resource checks run on every arm. Trace-quality classification during
  evaluation remains with the scorer so all attempted pairs stay visible.
- `diagnostic` uses only the calibration slot and leaves statistical
  evaluation `NOT_RUN`. An optional pinned `native_profiler` object with
  absolute `path` and `sha256` enables process-tree counters for this mode.
  That scope includes the Python replay driver and fixture setup.

The configuration pins the score plan, the native binary for each arm,
and the toolchain record. Each slot pins exact ledger bytes. Arm paths are
absolute and arm options are passed to the existing CPU replay CLI. The
runner retains the actual ledger bytes, copied toolchain record, execution
sidecars with monotonic times in ns, resource snapshots, stderr, raw captures
and their hashes. The evidence summary uses integer schema version 1.
During measurement, changes to affinity, cgroup placement or limits,
clocksource, or boot ID invalidate execution. PSI and resource observations
are available for investigating drift. Controlled runs still require
coordination with other host users.

Execution, qualification, and statistical status describe separate
observations. Contention on the shared lock leaves execution `NOT_RUN`.
An unsupported native fixture reports `UNSUPPORTED`. Invalid inputs,
interruption, timeouts and environment drift report `INVALID` and retain
evidence collected up to the interruption. The process group is terminated
and the child reaped before the lock is released when the controller
handles interruption or timeout. Exit codes are 0 for successful execution
with no statistical failure, 1 for a scored failure, 2 for unsuccessful
execution and 3 for inconclusive scoring.
