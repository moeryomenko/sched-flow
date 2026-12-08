# Benchmark hardware capabilities

Run the discovery command in the same execution context as the benchmark.
The version 1 JSON manifest reports calling-thread affinity, visible CPU
and memory cgroup limits, effective SMT and cache domains, kernel CPU
features, memory, frequency policy, thermal sensors, clock sources and
advertised PMUs. Individual observations carry either `available` and a
value or `unavailable` and a reason. The manifest distinguishes absent
files from denied or malformed data.

```sh
python3 -B benchmarks/hardware.py
cmake -S benchmarks -B build/performance-tools -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build/performance-tools
python3 -B benchmarks/hardware.py --native-probe build/performance-tools/sched-flow-host-probe
```

The effective CPU set intersects calling-thread affinity with online CPUs
and the effective cpuset when those observations are available. The cgroup
record walks visible ancestors of a resolved cgroup v2 mount and reports
their quotas and limits. A cgroup namespace can hide higher ancestors even
when the visible hierarchy begins at `/`. The visible quota and memory
ceiling can therefore overestimate capacity available to the job. Host
memory totals describe procfs scope. [Linux cgroup v2 documentation](https://docs.kernel.org/admin-guide/cgroup-v2.html)

Cache sizes, host memory and memory limits are bytes. Governor frequency
bounds are kHz, thermal readings are millidegrees Celsius, and
`visible_cpu_quota_cores` expresses quota divided by period in CPU
equivalents. Kernel flags are intersected across the effective CPU set and
describe flags reported by Linux. PMU and IBS entries are advertisements.
Event access and the scope of actual measurements are recorded during
profiling.

The optional native probe creates a small io_uring instance, queries
reported operation support, and closes it without submitting I/O.
Policy, setup permission and opcode support are separate observations.
The probe reports numeric UAPI feature bits and opcodes. Flags,
registration options and successful execution of individual I/O
operations require separate validation.
