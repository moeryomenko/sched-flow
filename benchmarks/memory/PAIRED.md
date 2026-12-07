# Offline paired memory benchmark analysis

Run `python3 benchmarks/memory/paired.py runs.json --seed 0 --resamples 10000`.
The JSON result estimates the mean fixed-minus-system difference for throughput,
p99 and p99.9. Its percentile bootstrap 95% intervals resample complete,
independent run pairs with replacement, using the given seed and resample count.
It does not resample individual operations, choose a threshold, or issue a
release verdict. Protocol eligibility here checks only the minimum of 15
pairs; it does not verify run independence, randomization, duration, environment,
or any other requirement in the memory specification.

Input is one JSON object with `schema_version: 1` and a nonempty `pairs`
array. Each element has a unique nonempty string `pair_id` and two objects,
`system` and `fixed`. Each arm has exactly these fields:

- `configuration`: nonempty JSON object describing the shared workload and
  environment, including offer schedule, measurement duration, and units.
- `provenance`: object with lowercase full 40-hex source `revision` and
  64-hex `binary_sha256`. The same binary supplies both allocator modes.
- `offered`, `completed`, `rejected`: nonnegative integer offer counts,
  with offered equal to completed plus rejected and completed greater than zero.
- `throughput_per_second`: completed operations divided by the measurement
  interval in seconds.
- `p99_ns`, `p999_ns`: per-run completion latency percentiles in nanoseconds,
  measured from scheduled offer to terminal completion, for completed offers.

Configuration and provenance must match exactly across every arm and pair;
they are assertions by the producer, not independently verified facts. Use
separate input files for distinct configurations or binaries. A pair ID must
identify one independently repeated comparison, and each arm must represent
one run. Do not select or discard runs based on their outcomes.

To prepare summaries from per-offer traces, count every scheduled offer in the
measurement interval; classify each terminal outcome as completed or rejected.
Only completed offers contribute latency samples, using terminal completion
minus scheduled offer time. Compute each arm percentile from those samples with
one declared, consistent quantile method recorded in `configuration`. Derive
throughput using the same measurement interval and retain the original traces
and run metadata alongside the normalized input. Unresolved or other outcomes
must be resolved before normalization; they must not be hidden as rejections.
The tool does not read traces or verify summary calculations.

The output reports offered, completed, and rejected totals for each arm and
completed sample counts for each run. Rejected offers have no completion latency;
compare rejection and completion counts alongside latency. A p99.9 needs many
completion samples for useful tail resolution: with N samples only about
N/1000 lie above that quantile, so small runs can be dominated by one or a few
observations. Bootstrap intervals describe variation between supplied run-level
summaries, not uncertainty from limited within-run tail samples, and do not by
themselves establish reliable tail evidence.
