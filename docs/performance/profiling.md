# Benchmark profiling

Build the optional tools as a standalone Linux benchmark project. The
ordinary library and installed runtime build do not link the collector.

```sh
cmake -S benchmarks -B build/performance-tools -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build/performance-tools
build/performance-tools/sched-flow-perf-counter --output /tmp/counters.json -- /path/to/benchmark
```

The native collector preserves workload stdout and stderr. It creates a new
counter artifact, and a workload failure propagates through the executable's
exit status. Counter failures remain visible in the report without failing
an otherwise successful workload. This uses separate ungrouped Linux UAPI
events, enabled on exec and inherited by newly created tasks. The native
report includes raw count, time enabled and time running in nanoseconds.
The shared reader preserves the scaling ratio and identifies multiplexed
measurements. Zero running time is unavailable; an observed zero count
with valid running time is valid. [Linux perf_event_open manual](https://www.man7.org/linux/man-pages/man2/perf_event_open.2.html)

The counter scope covers the whole command and inherited tasks, including
warm-up and drain if the command performs them. Kernel and hypervisor events
are excluded from the native counters. The wait-based process statistics
have their own scope and units. Normalize only by validated useful operations
from the same interval. A measurement-phase operation count must not
normalize a whole-command counter.

The existing saturated capture accepts `--native-perf PATH` for the
collector and retains `--perf` for its legacy raw stat capture. Use
`--structured-perf-stat` to retain unscaled CSV and parse supported,
unsupported and uncounted events. Its scaled values are estimates from
perf's reported running percentage, which is rounded. Use
`--perf-record EVENT` for a diagnostic recording, repeating the option for
additional event names. Select event names from the executing host, such as
advertised AMD IBS event sources or available scheduler tracepoints.
Some IBS events require system-wide collection. `--perf-record-cpus LIST`
explicitly selects CPUs within current affinity for diagnostic system-wide
recording, which can include unrelated tasks running on those CPUs.
The receipt checks each requested event against the recording's event
metadata. A partial recording lists retained and unavailable events.
An event retained in the metadata does not establish a nonzero sample count.
Recordings preserve raw stderr and artifact hashes and remain development
evidence. The new options add separate before/after system PSI and visible
cgroup observations. The existing invocation without profiling options
does not start a profiler.

With `--ebpf-artifact FILE`, the capture adapter retains and hashes a
local artifact collected by a separate eBPF tool. The receipt marks its
provenance external and unverified. Phase-aligned profiling remains
planned. Run `python3 -B -m unittest discover -s benchmarks -p test_profiling.py`
for the counter validation tests.
