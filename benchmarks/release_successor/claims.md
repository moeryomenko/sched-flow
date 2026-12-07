# Synthetic release claim model

`claims.py` models reservation and arm transitions for tests only. It is not
an authority token, a real custody store, a dispatcher, or an implementation
of the recovery protocol. It does not open inputs, start processes, or verify
requests, signatures, reservations, capture bytes, teardown, or eligibility
for reserves. Callers must validate the complete frozen request independently.

Create a fresh SQLite database with `initialize(connection, store_id)`, close it, then
use `connect(path, expected_store_id)` for each operation and close each connection when done.
The caller owns store creation and its private directory. Each write checks the
synthetic marker, schema version and store identity in its transaction. The
composition passes the independently authenticated request store ID. Raw
SQLite connections are rejected. The marker is a local guard, not an
authenticated identity: copied or forged databases cannot be distinguished. `claim(connection,
request_sha256, phase, attempts, primary_ordinals, expected_store_id=...)` atomically reserves the ordered complete
attempt list, including reserves, and each ordered effective-block digest.
`primary_ordinals` is a set of zero-based positions independently derived from
the validated plans; this synthetic model cannot verify that classification.
Each attempt has exactly `family`, `case`, `load`, `slot_id`,
`descriptor_sha256`, `effective_block_sha256` (nonempty list), `order`
(`fixed-first` or `candidate-first`), and `arms` (two labels in execution
order, matching `order`). Slot tuples and block digests are unique
across distinct attempts, requests and phases; a digest can repeat within one
attempt and its multiplicity and order are retained. V1 plan IDs are local to a plan; choose distinct
slot IDs for the same cell across phases because reusing one is rejected.
Request digests must identify exact request bytes;
the model does not check this binding. An integrity conflict raises `Refused`
and rolls back the entire claim.

`start(connection, request_sha256, phase, ordinal, arm, effective_blocks)`
commits and syncs a started row before returning a process-local handle. The
ordinal is the zero-based request attempt position. The nonempty ordered
`effective_blocks` list must exactly match the reserved digests in the same
order, on each arm; phase must match the claim. The row stores that list as
compact ASCII JSON as an internal representation, not a wire commitment.
The operation also enforces arm order. Schema version 5 rejects earlier
synthetic databases; no migration or reset is provided. After synthetic capture and teardown,
`captured(connection, handle, capture_sha256)` records the supplied hash.
After the first arm it returns a live continuation, which must be supplied as
the final argument to `start` for the second arm on the same connection.
A handle is usable only with its original live connection, once. A started
row without a capture blocks either arm of that attempt after interruption;
it is never replayed. A completed first arm permits the second arm only through that live
continuation; after reconnect no recovery is supported. Any incomplete
attempt blocks starts of other attempts. A completed second arm ends the
attempt. Starts of reserves are always refused: this model has no independent
quality-eligibility decision. This state does not establish a quality
failure or authorize a reserve. Exceptions propagate for unavailable or
corrupt SQLite state; callers must fail closed.

Transactions use `BEGIN IMMEDIATE`, uniqueness constraints, foreign keys and
SQLite `synchronous=EXTRA`; concurrent claimers using the same database cannot
both reserve an overlapping slot or block. These guarantees depend on SQLite,
the filesystem and storage honoring locking and sync. This model cannot detect
a copied, restored, deleted, modified or rolled-back database, verify process
fencing, authenticate a store identity, or guarantee hardware durability.
A real deployment needs independent rollback-resistant custody, authenticated
recovery decisions, secure provisioning and separately approved dispatch.
Never treat this model or its database as proof of those properties.

Run the isolated tests with `python3 -m unittest discover -s
benchmarks/release_successor -p test_claims.py`.

The isolated process test calls `os._exit` immediately after each public
claim, first start, first capture, second start, and second capture returns.
On reopening the test database, it checks the committed rows, duplicate claim
refusal, replay refusal, and the incomplete-attempt fence. This observes
process interruption after committed API transitions on the tested host; it
does not simulate power loss. A separate child uses test-only SQLite triggers
to exit after a claim block insert, arm insert, or capture update but before
commit. Reopening observes rollback of the interrupted transaction; a rolled-
back capture leaves the previously committed start uncertain and fenced. A
rolled-back start has not returned to its caller, and no synthetic work is
run by that test. These checks do not prove behavior at every SQLite or storage
instruction. Real
recovery remains blocked pending external fencing and fresh authorization.


`custody_inspection.inspect_synthetic` reads one SQLite transaction snapshot
through a read-only connection. The caller supplies the independently validated
request digest, phase, store ID, ordered request attempts, plan-derived primary
ordinals and observed arm hashes. Those inputs must be derived independently
from exact request, plan, descriptor and capture bytes; this adapter does not
perform those validations. It compares all frozen attempt fields and ordered
blocks, the arm order and input commitments, and both observed capture hashes.
A complete primary and a never-started reserve with null observations are
accepted; incomplete, uncertain, missing-primary or inconsistent state is
refused. The returned frozenset contains unused reserve identities as
`((family, case, load), slot_id)`, suitable for synthetic scorer tests.

This is strictly synthetic Python-only evidence. The marker and transaction
snapshot do not authenticate the store or detect rollback, copying, forgery,
or unobserved execution. The result must never feed a real-mode verifier or
serve as release authority, reserve eligibility, or permission to dispatch.
