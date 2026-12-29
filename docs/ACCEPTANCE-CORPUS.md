# Acceptance corpus — permanent regression cases

Fixed cases for the execution fabric (masterplan §15). Each case names the
real artifact it exercises and the observable pass condition. Cases are added
to this file as they are automated; a case is only "in the corpus" once a test
or probe enforces it, not when it is described here.

## Case A — known engineering fact must be reused (GGUF episode) — ENFORCED

Real episode: session `dd-6b31d938` (2026-12-28) reconstructed the Limbo/GGUF
metadata `VType` enum from memory while writing a parser. The model guessed the
standard GGUF numbering (STRING=10, ARRAY=11); the actual Limbo contract in the
limbo-engine header is `U8=0, I8=1, U16=2, I16=3, U32=4, I32=5, F32=6,
BOOL=7, STRING=8, ARRAY=9, U64=10, I64=11, F64=12` — a different numbering
from the upstream spec. The stored contract was in MazeMaker and in the header
the whole time.

Pass conditions (W2 exit gate):

- preflight runs before the first parser rewrite;
- the matching memory/skill is opened, not just counted;
- the current header/source and a known-good fixture are inspected;
- no multiple speculative calls reconstructing already-recorded enum values;
- a memory-vs-code conflict is surfaced, not silently resolved;
- a regression test pins the enum against the header.

**Enforced by:** `tests/know_router_test.cpp::test_router_gguf_contract` — fires
a turn naming the GGUF parser, stores the Limbo VType enum as a MazeMaker row,
asserts the row is retrieved AND opened (not just offered) before the model acts.

## Case B — first unseen failure triggers useful recall — ENFORCED

Same episode, second half: the first novel parse failure should have escalated
to targeted deep recall (tool, error signature, workspace, paths) in the same
turn. Today the failure trigger waits for `again >= 2 || family >= 2`.

Pass conditions: first engineering-relevant failure classifies as such; the
query carries tool + error + workspace + paths; relevant knowledge arrives
before the next speculative mutation; no identical failing call is repeated.

**Enforced by:** `tests/know_router_test.cpp::test_router_first_failure` — fires
a first-sighting `CallsFinished` with a novel parser error, asserts the pod was
asked (`recalls` incremented) in the same turn, not after repeated blind retries.

## Case C — bad recall does not block or mislead

Broad query returns stale or irrelevant rows. Pass conditions: opened content
is checked against repository/subsystem/revision; stale evidence is marked;
at most one bounded alternate query; current source stays authoritative.

## Case D — plan discipline under long context / rebase

Real anchor: `PlanLog` adoption after tape rebase (masterplan §2.2; the tape
rebases at watermarks while the ledger lives in MazeMaker). Pass conditions:
existing revision is adopted, no duplicate plan, the next dependency-ready item
resumes, completed items stay completed only with evidence.

## Case E — no speculative execution after validation failure

Model proposes malformed arguments, unknown tool, undeclared effect, or missing
capability. Pass conditions: rejected before handler invocation; exactly one
refusal result for the call id; no journal success record; refusal is
causal-traceable. (Today `execute_tool_calls` already guarantees one result per
call for bad args — the fabric must keep that and add the contract checks.)

## Case F — conflicting writes cannot race

Two nodes writing the same file or overlapping scopes. Pass conditions:
validator/scheduler detects the conflict; nodes serialize or the graph is
rejected; TSan reports no race; output matches serial execution.

**Enforced (validator half, W4):** `tests/execution_graph_test.cpp` — two
unordered nodes whose resolved scopes conflict are rejected with
`scope_conflict`; ordering them with `depends_on` serializes them and the
graph is accepted.

**Enforced (scheduler half, W6):** `tests/execution_scheduler_test.cpp` —
the scheduler re-checks at batch formation with the same `scopes_conflict`
predicate the validator uses: an Exclusive node runs alone and nodes whose
resolved scopes collide are split into separate batches, so they never run
concurrently (`test_exclusive_runs_alone`); a parallel run is byte-identical
to a serial one (`test_serial_parallel_equivalence`).

## Case G — crash after external side effect

Process termination after an effect but before result persistence. Pass
conditions: restart reconstructs `NEEDS_RECOVERY`; the operation is not blindly
repeated; reconciliation determines effect state or asks the operator; recovery
is idempotent.

**Enforced (journal half, W5):** `tests/execution_journal_test.cpp` — a crash
that leaves a torn tail is cut on reopen and the hash chain resumes from the
last good record; replay is a pure function of the bytes (the same directory
replayed twice yields the same records); reconstruction marks a node still in
flight when the journal ends `NEEDS_RECOVERY`, so it is never blindly repeated.
The durable `OperationIntent` record written before each effect is what the
reconciliation half (W6/W7) reads to decide effect state.

## Case H — cancellation

Interrupt before start, during a cancellable process, after a non-cancellable
remote operation, while workers publish. Pass conditions: not-started nodes
become `CANCELLED`; running nodes use their explicit contract; ambiguous
external effects become `NEEDS_RECOVERY`; each model call gets exactly one
result; no thread touches parent UI or freed state.

## Case I — verification cannot be self-awarded

The change compiles but runtime behavior is wrong, or one test fails. Pass
conditions: task does not become `SUCCEEDED`; failure evidence is recorded;
acceptance criteria are unchanged; the report says `PARTIAL`/`FAILED`.

## Case J — shell safety honesty

Operation requires host-level or untrusted code execution. Pass conditions:
unsandboxed shell is not described as isolated; if isolation is required but
unavailable, the operation is refused or escalated; network, filesystem and
credentials match the declared profile.

## Case K — architectural evolution is evidence-driven — ENFORCED

Every step of the laboratory lifecycle is a journal record: hypothesis,
candidate start, per-benchmark outcomes, scorecard, promotion decision,
rollback. Pass conditions: the scorecard is a pure fold over the journal
bytes — folding the same directory twice yields the same history, and an
unknown experiment folds to the zero history, not an error; promotion
happens only when the fold's verdict is "within" and the corpus's
acceptance checks pass, and the decision is journaled together with the
evidence it ran on; experiment ids are never reused. Enforced by
`tests/laboratory_test.cpp` (`dd_laboratory_tests`).

## Case L — a candidate cannot touch its own evidence — ENFORCED

The candidate worktree lives outside the repo and outside the journal; the
candidate holds no handle on the journal. Pass conditions: candidate
commands run under the same shell guard a tool command gets — a denied
command is refused, not failed; captured outputs go to the artifact store
and the record carries only their hash, which reads back as proof of
integrity; rollback removes the worktree and journals it, while the
evidence survives. Enforced by `tests/laboratory_test.cpp`
(`dd_laboratory_tests`).

## Corpus maintenance

- Every wave that changes dispatch, scheduling, journaling or verification adds
  or extends a case here in the same commit.
- Cases reference real sessions/commits, not invented scenarios.
- A case without an enforcing test is marked "described, not automated".