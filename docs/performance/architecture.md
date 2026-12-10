# Performance engineering architecture

Phase A keeps discovery, collection, workload execution, and statistical
evaluation at the benchmark boundary. The runtime can be built and used
without these tools. Local research uses the existing CPU fixture, trace
reconciler and paired scorer. The release-specific preflight and scoring
contracts continue to apply to release evidence.

```mermaid
flowchart TD
    A["Host lock and execution preflight"] --> B["Capability manifest and artifact pins"]
    B --> C["Qualification and calibration ledger"]
    C --> D["Frozen configuration and held-out ledgers"]
    D --> E["Fresh paired workload processes"]
    E --> F["Existing paired scorer"]
    F --> G["Evidence summary and raw artifact digests"]
    B --> H["Opt-in diagnostic capture"]
    H --> G
```

The optional C++ helper acquires Linux hardware counters. The Python
orchestration resolves effective host capabilities, retains evidence and
reuses existing fixture and scoring schemas. Counter availability,
workload correctness, and statistical decisions have separate status
fields. A failed gate leaves its raw inputs and diagnostics available
for review.

- [Benchmark inventory and coverage](benchmark-inventory.md)
- [Phase A plan](phase-a.md)
- [Hardware capability manifest](hardware-capabilities.md)
- [Profiling scope and commands](profiling.md)
- [Experiment reproduction and evidence](experiment-protocol.md)
- [Archived local research results](archive/research-results.md)
- [Prioritized performance investigations](optimization-backlog.md)
- [Independent review](independent-review.md)
- [Comparative fixture protocol](comparative.md)
- [Compiler experiments](compiler-experiments.md)
