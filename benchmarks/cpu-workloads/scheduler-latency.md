# Linux scheduler latency attribution

`scheduler_trace.scheduler_record_command` constructs a scheduler
tracepoint recording on an explicit CPU set with `CLOCK_MONOTONIC`.
Decode a dedicated recording with the following command.

```sh
perf script -i scheduler.data -F time,event,trace --ns --show-lost-events
```

The parser selects task IDs from each tracepoint payload. A wakeup is
associated with the target task rather than the task that emitted the
tracepoint. Trace qualification needs CPU coverage for worker execution,
migration and wakeup sources, plus known trace boundaries and a loss
check. A restricted capture can miss wakeups emitted outside its CPU
set. Such a capture is insufficient for causal attribution.

The evaluator consumes a single operation, timestamps for the worker
that received it at dispatch, and that worker's ordered trace. Time
before dispatch counts as runtime wait. Runnable delay between dispatch
and body entry, and runnable preemption inside the body, count toward
Linux scheduler wait. On-CPU time inside the body counts as execution.
Completion delivery is measured from body exit to completion. The
four durations sum to the submission-to-completion latency. Unknown
state, trace loss, and blocking inside the body invalidate this model.

The saturated-SMT adapter joins audited `successor-mixed-tid-v1`
receipts to decoded kernel events under an independently verified common
PID and monotonic clock namespace. It checks matching worker TIDs at
body entry and exit, rejects duplicate or overlapping receipts on the
same worker, and retains per-operation durations plus per-class medians.
The native terminal callback is the completion boundary for this
adapter. Runnable time before the runtime's dispatch marker remains
part of runtime wait because the work has not been assigned to that
specific worker yet. Dispatch and both body timestamps must occur while
the linked worker is on CPU. Timestamp ties at context switches are
permitted.

The local probe could not read scheduler tracepoints with the available
permissions, so live attribution is `NOT_RUN`.

Run `scheduler_run.py` against the installed hosted
`sched-flow-scheduler-contention` fixture to qualify idle, restricted,
oversubscribed, sibling, or separate-core execution. It records
inherited CPU affinity, completed work, raw timing, and cgroup
`cpu.stat` and PSI before and after the run. The quota scenario
requires a dedicated cgroup with a finite CPU limit and a positive
throttle count. For example, start a transient service with
`systemd-run --user --wait --pipe --collect -p CPUQuota=10%`, give it
an explicit unit name, and run the tool with `--case quota` and
`--expected-scope` naming that unit. Use a fresh output directory and
pin the binary with `--binary-sha256` for every run. These checks cover
workload execution and resource constraints. Causal attribution uses
the separate trace join.

Use `--case external-contention` for a fixture-owned competitor with
the same process priority, or `--case mixed-priorities` to increase the
competitor's nice value by five. Both variants pin the workload and
competitor to one logical CPU and require the competitor to accumulate
CPU ticks during the fixture invocation. The runner verifies the actual
CPU mask and nice value and reaps the competitor on completion.

Use `scheduler_trace_run.py` with the native
`sched-flow-saturated-smt` executable and its SHA256 digest to record
and join a bounded mixed TS/VES diagnostic. The recorder requires
access to all four scheduler tracepoints and complete online CPU
coverage. Supply `--common-namespace` only after verifying that
tracepoint IDs and fixture IDs use the same PID and time namespaces.
The runner retains the perf data, runtime receipts, decoded events,
and per-operation attribution when the capture qualifies.
