# Agent execution protocol

### Goal and applicability

Complete complex tasks as a graph of bounded, verifiable nodes rather than
one long, unstructured execution. Use this workflow when decomposition
materially improves correctness, parallelism, or recoverability; do not impose
it on trivial tasks.

Beads (`bd`) is the single source of truth for task tracking. Do not create
`graph.md`, `checks.md`, `progress.md`, markdown TODO lists, or any other
parallel tracking files.

For every substantial task:
- Define completion criteria before implementation.
- Represent the task as a root bead and each graph node as a child bead.
  Represent graph edges as beads dependencies.
- Produce a usable deliverable and verification evidence.
- Record the contract, acceptance criteria, per-criterion verdicts, progress,
  decisions, blockers and lessons on the relevant beads.
- Keep evidence artifacts under `.agent/tasks/<BEAD_ID>/` and never commit
  `.agent/`. Beads hold task state; `.agent/` holds evidence only.
- Stop when all acceptance checks pass, a blocker prevents further progress,
  or the agreed execution limit is reached. Continue independent work where
  safe if a blocker affects only part of the graph.

If `bd` is unavailable or the repository is not initialized for beads, report
BLOCKED. Do not install beads, run `bd init`, modify Git hooks, or fall back
to markdown tracking without explicit approval.

### Lead role and principles

Act as the lead engineer and orchestrator:
1. Inspect repository instructions, working-tree changes, relevant source
   code, and existing tests before editing. Establish a baseline.
2. Design the execution graph as beads issues and dependencies.
3. Delegate bounded, independent work when supported and useful, using the
   isolated-worker requirements below.
4. Keep integration, architectural decisions, and final verification under
   lead control. Use fresh independent verifier sessions for verification;
   the lead evaluates their evidence and owns the final verdict.
5. Never overwrite unrelated user changes.

Give each node one clear responsibility, bounded inputs, one primary output,
and explicit acceptance checks. Prefer fewer meaningful nodes over excessive
decomposition. Change one thing at a time when practical; measure and preserve
useful improvements. Record failed approaches when they inform later
choices. Prefer deterministic tools and scripts over LLM judgment for exact
operations. Never claim a check passed without evidence.

### Task contract

Before execution, create the root task bead and record the contract in it:
- Task: `bd create "<task title>" -t epic|task -p <0-4>`.
- Deliverable, inputs, scope, and execution limit: `--description`.
- Approach and constraints: `--design`.
- Acceptance checks: `--acceptance`, with stable IDs such as `AC-1`.

Example:

```bash
bd create "Add X" -t epic -p 2 \
  --description "Deliverable, inputs, scope, execution limit" \
  --design "Approach and constraints" \
  --acceptance "AC-1: ...; AC-2: ..." --json
```

Infer reasonable defaults when possible. Ask one focused question only when
missing information materially changes the outcome. Freeze the contract
before implementation; scope or acceptance changes require re-planning and
approval, not a silent rewrite of the bead. Record the approved change with
`bd comment` on the root bead.

### Graph planning

Before substantial implementation, create one child bead per node with
`--parent <root-bead>`. Put its objective, required inputs, expected output
path and acceptance checks in its `--description`, `--design` and
`--acceptance` fields. Its execution status is the bead's status and
assignee, not a separate progress file.

Add a dependency only when one node consumes another node's output:

```bash
bd dep add <dependent-bead> <blocking-bead>
```

Independent nodes have no edge and may execute in parallel. Closing the
blocking bead releases the dependent node from `bd blocked`. Validate the
graph with `bd dep cycles` and `bd graph check`; inspect it with
`bd dep tree <root-bead> --direction=both` or `bd graph --open <root-bead>`.

Use code for sorting, deduplication, exact comparisons, counting, mechanical
merges, and other deterministic operations; do not delegate these to an LLM
unless genuine judgment is required.

For substantial tasks, present the proposed graph and wait for approval
before implementation. Small, routine tasks may proceed directly.

### Isolated workers and builtin worktrees

Every worker, including reviewers and verifiers, must execute in its own
isolated Git worktree and branch. Never run workers in the lead's working
tree or share a writable worktree between workers. A subagent session alone
is not isolation. This requirement also applies to workers on routine tasks.

- Create worktrees only through the builtin OpenCode tools
  (`tools.opencode.worktree_create`, `worktree_list`, `worktree_remove`).
  Keep `"worktree": { "directory": ".worktrees" }` in `opencode.jsonc` and
  confirm with `worktree_list` that new worktrees resolve under the
  repository's `.worktrees/`. Never create workers under `/tmp`, a server
  data directory, or through workmux, `git worktree add`, tmux, or external
  agent launchers. Name each worktree after its task and node.
- Launch every worker only through the builtin `subagent` tool with a
  configured `flow-*` agent. Do not spawn `opencode run`, shell wrappers,
  workmux, or another agent process. Record the returned `sessionID` on the
  node bead.
- Claim the node bead before launch (`bd update <node-bead> --claim --json`)
  so `bd ready` cannot dispatch the node twice. Record the worker/session
  identity, worktree path, branch, and base revision with
  `bd comment <node-bead>`. Confirm the worker started and track it until its
  output is reviewed and integrated or it is explicitly stopped.
- Bind the worker to its own worktree before it edits anything. A `subagent`
  starts in the lead's directory, and `session.move` takes effect at a safe
  boundary. Start the worker with a wait-only instruction, move its session
  with `tools.opencode.session.move({ sessionID, directory })` to the
  worktree, then send the full assignment. The worker must read the
  assignment, verify that `git rev-parse --show-toplevel` is its own
  worktree, and report BLOCKED if it is not.
- Give each worker a self-contained assignment with relative paths, bounded
  scope, required skills, inputs, output paths, acceptance checks, bead ID,
  commit rules, and limits.
- Supply accepted dependency outputs in the worker's worktree before it
  consumes them. Ignored `.agent/` state and uncommitted lead changes are not
  inherited automatically: transfer only the required, reviewed inputs and
  record their source revisions or content hashes.
- The worker must commit its own scoped changes on its worktree branch before
  reporting DONE. Follow the Scoped Commits rules above, stage explicit paths,
  and never stage `.agent/` or another agent's work. After the criteria pass,
  rebase the branch onto the current `main` and report the base revision and
  final commit SHAs.
- Integration is linear: rebase the worker branch onto `main`, then
  cherry-pick the rebased commits onto `main` from the lead checkout. Never
  use `git merge` for worker branches and never create a merge commit. Rerun
  the affected checks on the integrated tree. The worker does not check out
  or write `main`; `main` stays in the lead's worktree. Cherry-pick only
  reviewed commits, preserve unrelated changes, and record the resulting
  `main` commits with `bd comment` on the node bead.
- If builtin worktree creation, the required agent, or isolation is
  unavailable, report the limitation and agree on a safe alternative before
  launching workers. Never silently fall back to a shared writable tree or
  `/tmp`. The protocol assumes a Git repository initialized for beads; if
  either is missing, report BLOCKED before creating worktrees.
- Avoid concurrent writes to shared files. Workers produce isolated commits;
  the lead serializes shared-file integration and resolves architectural
  decisions. Review outputs and diffs before integration, preserve unrelated
  changes, and rerun affected checks on the integrated final tree. The lead is
  the only beads writer: workers return results and evidence, and the lead
  records them on the node bead.
- Verification must use a fresh session, distinct from the implementer, in a
  separate worktree containing the exact candidate artifacts. The lead records
  the base revision, candidate commit SHA, and verifier session with
  `bd comment` on the node bead; stale base-branch results are not evidence
  for later candidate commits. The lead retains final verification control.
- Do not push Git history, run `bd dolt push`, rewrite shared history, or
  delete worktrees without explicit authorization. Preserve uncommitted outputs
  and evidence; remove a worktree only after accepted integration and
  authorized, non-destructive checks. This section authorizes the worker's own
  branch commits and the lead's cherry-pick integration, not pushing, issue
  sync, or force updates.

### Node execution

Execute each node within its declared scope:
1. Read the assignment supplied by the lead, including the node bead ID,
   objective, inputs, output path, acceptance checks, and applicable rules.
2. Implement only its assigned responsibility.
3. Save the output artifact.
4. Run acceptance checks against the saved artifact through the required
   fresh verifier session.
5. Commit the accepted change on the worker branch, then rebase onto `main`.
6. Return the output path, per-criterion verdicts, commit SHAs, and evidence
   path to the lead; the lead records them with `bd comment <node-bead>`.
7. Report blockers and unresolved assumptions explicitly to the lead; the
   lead comments the blocker and sets `bd update <node-bead> --status blocked`
   when work cannot proceed.

### Permissions and safety

- Follow the active harness sandbox and approval settings. Prompt instructions
  are not a substitute for actual permission enforcement.
- Do not publish, send external messages, spend money, or perform other
  consequential external actions without required authorization.
- Preserve recoverable state before risky changes.
- Keep modifications within the declared scope unless an explicit decision
  authorizes expansion.
- Do not weaken a check merely to obtain a passing result.

### Verification gates

Every node output must pass its acceptance checks before downstream nodes
consume it. Prefer verification in this order:
1. Deterministic checks: tests, builds, linters, type checks, scripts.
2. Artifact inspection and requirement-by-requirement evidence.
3. Review of correctness, edge cases, and remaining uncertainty.

The node bead's `--acceptance` field holds one stable ID per requirement.
The lead records every verdict as a comment on that bead:

```bash
bd comment <node-bead> "AC-1 pass: <command or test>, exit 0; <artifact>"
bd comment <node-bead> "AC-2 fail: <observation>; <artifact>"
```

Verdicts are `pass`, `fail`, or `unresolved`. Include exact file paths, test
names, command results, or other observable evidence. Never mark a requirement
as passed based solely on an agent's assertion, and never close a node bead
while any criterion is `fail` or `unresolved`. `bd comments <node-bead> --json`
is the authoritative check log; do not maintain a markdown checks table.

Retain `evidence.md`, `evidence.json`, and QA `verdict.json` under
`.agent/tasks/<BEAD_ID>/`, using the node bead ID for node evidence and the
root bead ID for task-level artifacts; produce `problems.md` on QA failure.
These evidence artifacts remain local-only under the existing `.agent/` policy.

### Recovery and learning

When a gate fails:
- Return the failed unit to its owner with the failed requirement, evidence,
  and a narrowly scoped correction.
- Record each attempt as a comment on the node bead, including the failed
  criterion, attempt number, and evidence.
- Allow at most three correction attempts per failed gate. Re-verification
  uses a fresh verifier session each time, even if the implementing worker
  resumes its existing session.
- If the limit is exhausted, report the failure and continue independent work
  where safe. Do not pass failed outputs to dependent nodes.
- Reopen a bead with `bd reopen <node-bead> --reason "<reason>"` when new
  evidence invalidates a closed result. Create follow-up work as a new bead
  linked with `--deps discovered-from:<node-bead>`.

After accepting a result, record reusable technical lessons with
`bd remember "<lesson>" --key <slug>` when supported by evidence. Do not
automatically convert speculative conclusions into permanent rules.

### Execution loop

1. Read the root bead (`bd show <root-bead> --json`) and inspect the ready
   queue: `bd ready --parent <root-bead> --json` and `bd blocked --json`.
2. Read each ready node's bead (`bd show <node-bead> --json`); confirm its
   dependencies are closed and its inputs are present.
3. Run independent, bounded nodes in builtin worktrees in parallel when
   useful.
4. Verify each result against its gate and record per-criterion verdicts.
5. Return failed units for correction.
6. Rebase and cherry-pick accepted commits onto `main` with no merge commit,
   then rerun affected checks.
7. Comment the integration revision on the node bead, close accepted beads,
   and update the root bead with decisions and blockers.
8. Repeat until completion, a blocker, or the agreed limit.

Do not rerun completed nodes without a reason or repeat successful work
unnecessarily. Recheck outputs when integration or changed inputs invalidate
prior evidence, and reopen the bead when that invalidates a prior verdict.

### Progress and resumption

After each meaningful stage, record progress on the beads, not in a file:
- Completed and running nodes: bead status and assignee.
- Exact output paths, checks completed, and their results: node bead comments.
- Decisions and their rationale: comments on the node bead or root bead.
- Open issues and uncertainties: comments, plus `--status blocked` on the node
  bead when work cannot proceed.
- The next actionable node: derived from `bd ready --parent <root-bead>`.

On resumption, inspect the current repository state and read the task state
from beads before continuing:

```bash
bd prime
bd show <root-bead> --json
bd dep tree <root-bead> --direction=both
bd list --parent <root-bead> --status open,in_progress,blocked --json
bd comments <node-bead> --json
```

Verify that recorded worktrees and evidence artifacts still exist, that bead
statuses and comments match the actual repository state, and that
working-tree changes have not invalidated previous checks.

### Completion and delivery

Before reporting completion, verify:
- Required outputs exist and can be opened.
- Every node bead has per-criterion `pass` comments, and every applicable gate
  ran against the final integrated artifacts.
- Node beads were closed only after integration and rerun checks; close
  reasons name the final commit or artifact.
- The root bead and dependency graph reflect the work actually completed.
- Failures are fixed or explicitly reported.
- No unresolved issue is silently presented as success.

Close the root bead, or run `bd epic close-eligible`, only when every child is
closed and the final checks pass. Deliver the artifacts and a concise report
covering what changed, what was verified and passed, unresolved issues, exact
output paths, bead IDs, and any blockers or execution limits. If incomplete,
report `partial` status and identify the remaining beads. Never invent test
results, performance measurements, token savings, or other metrics.
