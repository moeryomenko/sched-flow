# Local FIFO calibration — 2026-12-01 UTC

The [procedure and gates](../README.md) were frozen in Git before the runs.
Six fresh processes ran the 1.5 s replay on the authorized AMD Ryzen 7
7800X3D host (Arch Linux, `7.3.6-arch1-2`, x86-64, CPython 3.14.10).
`SCHED_OTHER`, CPUs 0–15 allowed, default 5 ms GIL switch interval.
No pinning, isolation, or frequency/thermal control was applied.
The six commands completed and all offer ledgers reconciled.
**Timing comparison is inconclusive:** all six runs failed the frozen
producer-lag gate; three also had unsubmitted offers. This run measures the
standalone harness under load and does not establish a runtime baseline
for an adaptive-policy win or release support.

## Offered outcomes

All counts refer to the end of the observation window. Misses use due
accepted offers; deadline failures use all due offers. The oldest
unfinished age is measured from the scheduled offer.

| Split/repeat | Offered | Unsubmitted | Rejected | Expired | Accepted misses / due accepted | Deadline failures / due offered | Accepted unfinished (oldest, ms) |
|---|---:|---:|---:|---:|---:|---:|---:|
| Calibration 0 | 4,125 | 0 | 0 | 23 | 23 / 4,101 | 23 / 4,101 | 1 (0.25) |
| Calibration 1 | 4,125 | 0 | 0 | 0 | 0 / 4,098 | 0 / 4,098 | 1 (0.25) |
| Calibration 2 | 4,125 | 0 | 0 | 23 | 27 / 4,100 | 27 / 4,100 | 1 (0.25) |
| Evaluation 0 | 6,250 | 1 | 846 | 1,257 | 1,452 / 5,372 | 2,291 / 6,211 | 30 (6.33) |
| Evaluation 1 | 6,250 | 6 | 767 | 1,334 | 1,453 / 5,449 | 2,216 / 6,212 | 29 (6.17) |
| Evaluation 2 | 6,250 | 18 | 858 | 1,316 | 1,561 / 5,357 | 2,413 / 6,209 | 15 (6.67) |

The oldest unsubmitted offers in evaluation repeats 0–2 were 0.17, 1.00
and 3.00 ms old. No trace loss was recorded. Late submissions remain in
the scheduled-offer denominator, so the accepted-only counts do not hide
producer backlog or rejection.

## Throughput, conditional latency, and cost

Rates are jobs/s over 1.5 s. Latency p95 is offered-to-completion for the
listed completions only; over-250 µs counts cover submitted offers only.
CPU is process CPU time across the replay. RSS is the process high-water
mark, including setup and bookkeeping, in bytes.

| Split/repeat | Completion / on-time rate | Completions (p95, ms) | Lag >250 µs | CPU s | CPU µs/on-time job | Peak RSS bytes |
|---|---:|---:|---:|---:|---:|---:|
| Calibration 0 | 2,734.0 / 2,734.0 | 4,101 (1.33) | 587 | 0.911 | 222.2 | 45,502,464 |
| Calibration 1 | 2,749.3 / 2,749.3 | 4,124 (1.65) | 693 | 0.923 | 223.9 | 45,948,928 |
| Calibration 2 | 2,734.0 / 2,731.3 | 4,101 (1.86) | 929 | 0.943 | 230.2 | 46,080,000 |
| Evaluation 0 | 2,744.0 / 2,617.3 | 4,116 (7.98) | 5,775 | 1.069 | 272.3 | 46,804,992 |
| Evaluation 1 | 2,742.7 / 2,667.3 | 4,114 (7.86) | 5,764 | 1.059 | 264.7 | 47,157,248 |
| Evaluation 2 | 2,695.3 / 2,532.7 | 4,043 (8.06) | 5,757 | 1.057 | 278.2 | 46,862,336 |

Payload capacity was 9,437,184 bytes in all runs; replay minor faults
ranged from 23 to 46, with no replay major faults. PMU counters, reclaim
and native resource accounts were not collected. The p95 variation is
descriptive across short repeats. There is no usable p99 or extreme tail
estimate under the sample floor. The repeats do not establish an
independent-trials error bound. Each split replays the fixed reference at
its own offered load; no candidate policy was measured.

## Reproduce the input ledgers

Use the [commands](../README.md#local-calibration) and compare trace SHA-256
values. Measured event and summary values can vary with the host and load.
The evaluator emits per-class data and separates producer, queue and
service time for each replay. The recorded raw files are local evidence.

| Split/repeat | Trace SHA-256 |
|---|---|
| Calibration 0 | `8e7983be9f2a17a7347ab0bda9dc5d21239503855c857147f161463b77c4c3ef` |
| Calibration 1 | `bd66588d4890bb5b705964facdcc4d105b2a6c89bcb36903efed6e0f36e7b3d0` |
| Calibration 2 | `3d85cae7dd3e0bf6f4aecb1417adac1d0450435c1f989725fba2935316631327` |
| Evaluation 0 | `63c774c99f36703bcfd9d662ccb41220cbac41fcdf25fdf63e93dd9bbafd83ee` |
| Evaluation 1 | `cf6b91addbd6a2d6acd8415043c083366a1ce759573500e7a59927172ee180a9` |
| Evaluation 2 | `b9f1d7e002b61ac1903591e62fab3a6d538866839e8381aafcd27f242a9c6e9c` |
