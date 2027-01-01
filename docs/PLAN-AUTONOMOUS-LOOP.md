# PLAN — the closed autonomous loop: planning → execution → verification → learning

Status: **implemented and verified.** Authored 2027-01-01 against Ariadne HEAD `63cb367`
(`/home/alca/projects/ariadne`). Audience: the building harness (or engineer).

This plan is self-contained. The baseline in §1 describes the working tree at the cited revision.
Look up those baselines with `git show 63cb367:<path>`. The implementation
notes below describe the current runtime. **Re-read the seam before editing it** — line numbers drift, symbols
do not. If a run contradicts this plan, correct the plan in the same commit;
never special-case the observed input (plan.md protocol).

Traceability to the operator's draft (German, 6 sections):

| Operator draft | This plan |
|---|---|
| §1 Planning an die Execution Fabric anschließen | Phase 1 (§4) |
| §2 Task-Level Verification | Phase 2 (§5) |
| §3 Mehrstufige Ausführung und Replanning | Phase 3 (§6) |
| §4 Verified Learning | Phase 4 (§7) |
| §5 Architectural Evolution Laboratory | Phase 5 (§8) |
| §6 End-to-End-Integration (empty in the draft) | Phase 6 (§9) — designed here, flagged as an addition |

---

## Runtime behavior

- TUI and headless runs advertise the proposal tool when the execution fabric
  is enabled. Proposals require a durable journal. Model-authored checks use
  operation results and workspace file predicates. Build and test commands
  run as separately authorized operations.
- Revision zero is journaled with its digest. Resume holds the journal's
  writer lock while reconstructing and accepting the revision. Committed
  definitions and the task outcome remain fixed across revisions. A check
  referencing a replaced node follows the declared replacement. An ambiguous
  side effect requires operator recovery.
- Tool responses carry the terminal event sequence and per-node evidence.
  The learning worker validates the corresponding terminal round from the
  configured journal root before crediting distinct task runs. Repeated
  patterns can produce deterministic probation skills when authoring is enabled.
- Verified bottlenecks produce journaled hypotheses. The lab can also derive
  them from existing journals with `ariadne-skills lab derive`. Candidate and
  baseline commands run in separate worktrees through the native sandbox.
  The gate requires fresh paired evidence and explicit operator approval.

Execution journals created before node definitions were fingerprinted remain
readable. Resume requires the recorded fingerprints for any committed nodes.

Verification on 2027-01-01 passed all 135 test binaries and the documentation
audit. The execution adversarial and learning service ASan/UBSan and TSan
variants passed. A localhost model stub also drove the rebuilt headless agent
through two replans and two probation drafts. The rebuilt lab CLI published the
cited hypotheses, measured a candidate regression, refused approval, and
journaled rollback.

## 0. Goal

Implement a closed autonomous loop inside Ariadne: the agent proposes an
execution graph through an internal tool, the existing execution fabric runs
it, an independent verifier decides task success, the durable journal makes
every round recoverable and replannable, verified outcomes feed the learning
pipeline, and the evolution laboratory derives hypotheses from verified
bottlenecks. No new conversational machinery — the loop closes around what
already ships.

## 0.1 Hard constraints (operator-set, non-negotiable)

1. **No new GPT model. No Responses API. No new agent framework. No second
   agent loop.** `Agent::run_loop()` (`src/agent/agent.cpp`) is the only
   conversation loop. Everything in this plan hangs off it.
2. **No `std::mutex`, `std::lock_guard`, `std::condition_variable`** in `src/`
   or `include/` (AGENTS.md invariant). Fixed-slot rings, atomics, `SnapCell`,
   futex parking, `flock` only. No `std::atomic<std::shared_ptr>`.
3. **Trusted fields are always set runtime-side**: `task.id`, `workspace`,
   `source_revision`, `grants`. Model-generated grants are never accepted.
4. **Invalid graphs never fall back to legacy execution.**
5. **No arbitrary model-generated shell commands as task verifiers.** Build
   and test commands must be regular, authorized execution nodes.
6. **Unverified model claims are never stored as successful experience.**
7. **No automatic change to production runtime code** without passed gates and
   explicit promotion approval.
8. **All cores, always**: `make -j$(nproc) test` (standing operator
   instruction). Never a bare or `-j1` make. The full gate is ~7 min for
   128+ binaries.

## 1. Verified baseline (Befund)

Each claim from the operator's draft, checked against source at `63cb367`:

| # | Claim | Verdict | Evidence |
|---|---|---|---|
| 1 | `parse_proposal()` exists but has no caller | **TRUE** | Defined `src/execution/validate.cpp`, declared `include/dd/execution/validate.hpp`. The only other occurrence is the declaration. No caller anywhere in `src/`. |
| 2 | `ExecutionCoordinator::build_graph()` builds graphs only from already-generated tool-call batches | **TRUE** | `src/execution/coordinator.cpp` takes `const std::vector<core::ToolCall>&`. It hard-codes `task.acceptance_criteria = {"all calls returned a result"}` (`:117`) and `node.acceptance_checks = {"result:ok"}` (`:167`). |
| 3 | `TaskSpec::acceptance_criteria` are parsed and checked non-empty but never executed | **TRUE** | Parsed `src/execution/validate.cpp`; non-empty check `:468-469`. Only other reads: serialization (`src/execution/graph.cpp`) and the coordinator's hard-coded default. No executor exists. |
| 4 | `Scheduler::run()` decides `Succeeded` from `committed == n` | **TRUE** | `src/execution/scheduler.cpp`. The task is walked through `TaskState::Verifying` (`:812`) but no task-level verification work happens there. |
| 5 | The Evolution Laboratory exists but is a CLI workflow (`cmd_lab()`) | **TRUE** | `src/laboratory/{runner,gate,records}.cpp` + `include/dd/laboratory/*.hpp`; wired via `cmd_lab()` at `src/cli_main.cpp` (dispatch `:641`). Journal already carries the W11 event types (`ExperimentProposed` … `RollbackPerformed`, `include/dd/execution/journal.hpp`). |

Additional verified facts this plan builds on:

- **Node-level acceptance checks already execute** (the draft omits this):
  `src/execution/scheduler.cpp` runs `node.acceptance_checks`;
  `commit_gate()` in `src/execution/verifier.cpp`. `NodeState` already has
  `Verifying`/`Verified`/`Committed`/`Failed` (`include/dd/execution/graph.hpp`).
- **`TaskSpec` already carries the trusted fields** as struct members:
  `id`, `workspace`, `source_revision`, `grants` (`include/dd/execution/graph.hpp`).
  `TaskState` already has `Verifying` (`:93-101`). `canonical_json` and
  `graph_digest` exist (`include/dd/execution/graph.hpp`).
- **The journal is append-only, CRC-framed JSONL** with durability classes and
  a reconstruction section ("journal bytes back to task/node state",
  `include/dd/execution/journal.hpp`). `EventType` (`:45-78`) already
  includes `VerificationStarted`, `CheckPassed`, `CheckFailed`, `TaskTerminal`
  (`:56-65`) — task-level verification has slots in the format already.
  `event_type_from_name` (`:81`) must know every new name.
- **One-result-per-call invariant**: every call gets exactly one result
  (`Agent::execute_tool_calls`, `src/agent/agent.cpp`; ADR §2). Preserved
  by every phase below.
- **The fabric seam exists**: `execute_tool_calls` tries the
  `ExecutionCoordinator` first when `fabric_enabled && registry`
  (`src/agent/agent.cpp`); a decline falls back to legacy. The
  proposal path in Phase 1 must NOT inherit that fallback.
- **Fabric config**: `execution.fabric.enabled` (`src/dd_agent_main.cpp`,
  `src/dd_tui.cpp`), `execution.fabric.max_parallel`,
  `execution.fabric.journal_dir` (default `home.state()/execution/journal`,
  `src/dd_agent_main.cpp`). `Agent::fabric_grants` is the runtime
  grant set (`include/dd/agent/agent.hpp`); children receive only a subset
  (`src/tools/delegate_tool.cpp:272,672`).
- **Tool registration sites**: `src/dd_agent_main.cpp`,
  `src/dd_tui.cpp`, `src/tools/delegate_tool.cpp`, via
  `ToolRegistry::register_tool(const ToolEntry&)`
  (`include/dd/tools/registry.hpp`). `ToolEntry` shape:
  `include/dd/tools/tool.hpp` (name, toolset, schema, contract, handler,
  check_fn, availability metadata).
- **`ToolGate::veto(const core::ToolCall&)`** (`include/dd/agent/agent.hpp`),
  consulted per top-level call before execution, in call order, on the agent
  thread.
- **Learn pipeline** (surveyed at `63cb367`): router emits `know::Event` →
  `LearnService::sink()` → `QueueSink` (wait-free, drops; agent thread only
  ever pushes — `src/learn/service.hpp`) → learn thread → `EpisodeRecorder`
  → detectors (`FixedAfterFailure`, `LongSuccess`, `Pinned`) →
  `TemplateAuthor::author()` (deterministic, no model — `src/learn/author.hpp`)
  → `Reviewer::review()` → `SkillSink::write` (stamps `state: probation`) →
  `Ledger::record`. Extension points: new `know::Event` types, or
  `OutcomeRec{Outcome::Helped,Failed}` folded by `Stats::apply`; the `Record`
  variant (`src/learn/record.hpp`) and `Stats::apply` are the seams.
  `Lifecycle::step` promotes Probation→Active only after proven wins
  (`promote_wins=3`, `decay_allowance=0.9` — `include/dd/learn/lifecycle.hpp`);
  file frontmatter is the truth, journal mirrors, nothing is deleted
  (`src/learn/lifecycle.hpp`).
- **Learn test binaries** (Makefile:624-631, `mk/learn-*.mk`):
  `dd_learn_author_tests`, `dd_learn_credit_tests` (+tsan/asan),
  `dd_learn_inspect_tests`, `dd_learn_ledger_tests` (+asan/tsan),
  `dd_learn_lifecycle_tests`, `dd_learn_overlay_tests`,
  `dd_learn_service_tests` (+asan/tsan), `dd_learn_soak_tests` (+asan/tsan).
- **Build protocol** (plan.md, every wave, no exceptions): read the
  seam → change it → `make -j$(nproc) test` (green means the suite ran, not
  that it compiled) → run the thing that changed and look at its output →
  record the number in `docs/PARITY.md` and the claim in `README.md` → commit.
  One wave = one commit. A wave is done at the commit, not at the build.

## 2. Invariants (hold after every phase; grep-auditable)

- **I1 — One result per call.** Every tool call yields exactly one result:
  run, gate veto, cancellation, or error. The proposal path is no exception.
- **I2 — Trusted fields runtime-only.** `task.id`, `workspace`,
  `source_revision`, `grants` come from runtime config, never from proposal
  JSON. A proposal carrying grants is a validation error.
- **I3 — Fail-closed proposals.** A proposal graph that fails validation or
  execution returns an error tool result. It never falls back to legacy
  execution, never partially executes an unvalidated node.
- **I4 — Journal is the truth.** Every aggregate is a fold;
  `replay(journal) == live state`, bit for bit (`src/learn/record.hpp`,
  `src/learn/stats.hpp`). New events must obey the same property.
- **I5 — In learn, the file is the truth.** Skill frontmatter leads, journal
  follows, nothing is deleted (`src/learn/lifecycle.hpp`).
- **I6 — Probation is mandatory.** New learned skills activate only after
  demonstrated benefit (existing `Lifecycle` table unchanged).
- **I7 — No locks.** AGENTS.md invariant; the journal, scheduler and learn
  paths obey it.
- **I8 — Deterministic authoring.** No model in the learn author path: same
  detection → same draft (`src/learn/author.hpp`).
- **I9 — Agent thread only pushes.** `LearnService` is declared after
  router/catalogues; the agent thread never blocks on it
  (`src/learn/service.hpp`).
- **I10 — Governance is not drafting.** Lifecycle/curator keep running when
  drafting is off (`src/learn/service.hpp`).
- **I11 — Candidates cannot forge evidence.** The journal lives in home state
  outside every candidate worktree; a candidate holds no journal handle
  (`include/dd/execution/journal.hpp`, W11 comment).

## 3. Build protocol for the building harness

Per plan.md, extended for this plan:

1. Work the phases in order. Each phase is one commit; the phase is done at
   the commit, after its acceptance criteria pass.
2. Every build/test invocation: `make -j$(nproc) test`. All cores, no
   exceptions (standing operator instruction).
3. After each phase: run the thing that changed (the new test binary, the
   live probe named in the phase) and **look at its output**.
4. Record measured numbers in `docs/PARITY.md`; keep `README.md` claims true
   (plan.md step 5; ADR doc-honesty rule).
5. Sanitizers: TSan/ASAN on every touched concurrency, journal, scheduler and
   learn path (`mk/` already wires `*_tsan`/`*_asan` variants; follow the
   existing pattern).
6. If a run contradicts this plan, fix the plan in the same commit.

---

## 4. Phase 1 — planning connects to the execution fabric

**Operator §1.** Files: `src/agent/agent.cpp`, `include/dd/agent/agent.hpp`,
`src/execution/coordinator.cpp`, `include/dd/execution/coordinator.hpp`,
`src/execution/validate.cpp`, plus the two registration sites
(`src/dd_agent_main.cpp`, `src/dd_tui.cpp`).

### 4.1 Design

New internal tool **`ariadne_submit_execution_graph`**:

- **Registration**: at the fabric registration sites, guarded by the same
  config flag that sets `fabric_enabled` (`execution.fabric.enabled`). Not
  registered when fabric is off (constraint: "Tool nur bei aktivierter Fabric
  bereitstellen").
- **Schema**: derived from the proposal shape `parse_proposal()` accepts
  (`src/execution/validate.cpp`) — the same field list
  `canonical_json` serializes (`src/execution/graph.cpp:203,225`). Single
  source of truth: a parity test asserts every key `parse_proposal` accepts
  appears in the tool schema and vice versa, so schema and parser cannot
  drift.
- **Handler**: thin; the work lives in a new
  `ExecutionCoordinator::run_proposal(const core::Json& proposal, std::string& err)`
  (`src/execution/coordinator.cpp`). The registered handler may be a defensive
  stub returning an internal error, because dispatch never reaches it (below).
- **Intercept**: in `Agent::execute_tool_calls` (`src/agent/agent.cpp`),
  before normal registry dispatch: if the call name is the proposal tool and
  fabric is enabled, route to `run_proposal` and fill `results[i]` with the
  outcome **carrying the original `call_id`** (I1). This is the operator's
  "im Agent-Loop vor normalem Registry-Dispatch abfangen".

`run_proposal()` flow — fail-closed at every step (I3):

1. `parse_proposal()` → on error: tool error result listing the violation
   codes. Nothing executes.
2. **Overwrite trusted fields runtime-side** (I2):
   - `task.id` ← `make_task_id(...)` (existing helper,
     `src/execution/coordinator.cpp`). A model-supplied id is ignored.
   - `workspace` ← the agent's fabric workspace (the same source
     `build_graph` uses today).
   - `source_revision` ← runtime revision: `git rev-parse HEAD` cached at
     agent start; fall back to the configured revision string. Never from the
     model. (`TaskSpec::source_revision` already exists,
     `include/dd/execution/graph.hpp`.)
   - `grants` ← `Agent::fabric_grants` (`include/dd/agent/agent.hpp`). A
     proposal carrying grants is a validation error — check
     `parse_proposal`/`accept_graph` reject them, and add the rejection if the
     parser currently tolerates the field.
3. `accept_graph()` (existing, `src/execution/validate.cpp`) — extended so
   **`ToolGate` is consulted for every graph node** before that node executes
   (the gate today only sees top-level tool calls). Wire the gate into the
   coordinator's node-authorization step; a veto fails that node and journals
   `AuthorizationRefused` (event type exists, `include/dd/execution/journal.hpp`).
4. The **existing** `Scheduler` runs the graph. No new scheduler, no new
   execution path.
5. Result: a structured tool result — task id, final state, per-node
   verdicts, journal references (event seq/offsets), verification evidence —
   returned as the tool message with the original `call_id`.

**Fallback rule**: a proposal graph that fails validation or execution NEVER
falls back to legacy execution. The existing decline→legacy path stays for the
batch path only (`src/agent/agent.cpp`); the proposal path returns its
error as the tool result.

**Resume identity** (needed by Phase 3): the tool result includes the runtime
task id; a later proposal may carry `resume_task_id`. The coordinator
validates it against the journal root and reconstructs (Phase 3, §6).

### 4.2 Tasks

1. Add `ExecutionCoordinator::run_proposal` (`src/execution/coordinator.cpp`,
   `include/dd/execution/coordinator.hpp`): parse → overwrite trusted fields →
   `accept_graph` → `Scheduler` → structured result.
2. Wire `ToolGate` per node into node authorization (coordinator/scheduler).
3. Add the `ToolEntry` (schema from §4.1) and register it at
   `src/dd_agent_main.cpp` and `src/dd_tui.cpp` behind
   `execution.fabric.enabled`.
4. Intercept by name in `Agent::execute_tool_calls` before registry dispatch;
   fill the result with the original `call_id`.
5. Schema-parity test (schema keys ↔ `parse_proposal` accepted keys).

### 4.3 Acceptance criteria

- **A1.** Tool absent from the registry when fabric is off; present when on
  (test: registry listing both ways).
- **A2.** Model-supplied `grants`, `workspace`, `source_revision`, `task.id`
  are rejected or overwritten runtime-side — one test per field (I2).
- **A3.** Proposal naming an unknown tool → rejected with a violation code;
  zero nodes executed.
- **A4.** Valid proposal → nodes execute through the existing scheduler; the
  result carries the original `call_id`; exactly one result for the call (I1).
- **A5.** Invalid proposal → error tool result; zero nodes executed; no legacy
  dispatch happened (assert via a dispatch counter or registry spy) (I3).
- **A6.** `ToolGate` veto on a node → that node fails; the task is not
  `Succeeded`; `AuthorizationRefused` is journaled.
- **A7.** `parse_proposal` has a caller (test; `grep -rn parse_proposal src/`
  shows the coordinator).

### 4.4 Verification

`make -j$(nproc) test`; run the new execution tests; live probe: a session
with `execution.fabric.enabled` on submits a trivial graph (e.g. a
`read_file` node), then inspect the journal bytes under
`execution.fabric.journal_dir` and the tool result payload.

---

## 5. Phase 2 — task-level verification

**Operator §2.** Files: `src/execution/scheduler.cpp`,
`src/execution/validate.cpp`, `src/execution/verifier.cpp`,
`include/dd/execution/graph.hpp`, `include/dd/execution/journal.hpp`.

### 5.1 Design

Node-level checks already run (Befund: `scheduler.cpp`,
`commit_gate` at `verifier.cpp`). The gap is **task-level**:
`task.acceptance_criteria` are parsed and non-empty-checked but never executed
(Befund 3), and `Succeeded` is decided from `committed == n` alone (Befund 4).

- **Where**: after all nodes reach terminal states, `Scheduler::run()`
  transitions the task through the existing `TaskState::Verifying` walk
  (`src/execution/scheduler.cpp` — the walk exists, the work does not)
  and evaluates `task.acceptance_criteria` there.
- **Criteria grammar**: extend the existing check-grammar family used by node
  checks (`result:ok`, `invariant:file_exists:<path>` —
  `src/execution/coordinator.cpp`) with task-level predicates over
  journaled node results (e.g. `task:all_committed`, `result:<node_id>:ok`,
  `invariant:...`). `validate.cpp` already iterates criteria — add
  grammar enforcement there: **a criterion outside the allowed grammar is a
  validation error.** This makes "no arbitrary shell verifiers" structural,
  not a promise (constraint 5).
- **Verification nodes**: a graph node may be declared as a verification node
  (a regular `OperationSpec` running through the same `ToolGate` + grants +
  journal path); its result feeds criteria evaluation. Build and test commands
  are thus regular, authorized execution nodes, per the operator constraint.
- **Independence**: evaluation lives in `src/execution/verifier.cpp` (the
  existing verifier module), not in the node executor. Task-level invariants
  are checked independently of the nodes that produced the results.
- **Journaling**: use the existing `VerificationStarted` / `CheckPassed` /
  `CheckFailed` event types (`include/dd/execution/journal.hpp`) for task-level checks, with
  evidence (criterion text, verdict, node/journal references). `TaskTerminal`
  carries the final verdict (I4).
- **Terminal states**: `Succeeded` only when every criterion passed. Failed
  criteria → `Partial` (some nodes committed) or `Failed` (none) — the
  existing states (`scheduler.cpp`); no new state is needed.
  `BlockedForOperator` when a criterion demands operator action. A failed
  criterion therefore always produces a non-success state (operator §2).

### 5.2 Tasks

1. Extend the criterion grammar + validation (`src/execution/validate.cpp`).
2. Implement task-level evaluation in `src/execution/verifier.cpp`
   (predicates over journaled node results; reuse `commit_gate` machinery
   where the grammar overlaps).
3. Wire into `Scheduler::run()` between node completion and final state
   (`src/execution/scheduler.cpp`): compute `final_state` from
   verification results, not from `committed == n` alone.
4. Journal `VerificationStarted`/`CheckPassed`/`CheckFailed`/`TaskTerminal`
   with evidence for task-level checks.
5. Verification-node declaration + scheduling path (regular node, gate +
   grants apply).

### 5.3 Acceptance criteria

- **A8.** Task with a failing criterion → final state ≠ `Succeeded` (test).
- **A9.** Task with passing criteria → `Succeeded` only after verification is
  journaled; journal replay shows the events (test).
- **A10.** Shell-like criterion (e.g. `"run make test"`) → rejected at
  validation with a violation code (test; constraint 5).
- **A11.** A verification node runs through `ToolGate` + grants like any node
  (test).
- **A12.** Node-level checks unchanged: existing execution tests pass
  (regression).
- **A13.** Journal fold determinism: `replay(journal) == live state` bit for
  bit with the new events (I4; extend the existing journal tests).

### 5.4 Verification

`make -j$(nproc) test`; run execution + journal test binaries; live probe:
submit a graph whose criterion fails, then inspect the journal bytes and the
terminal state.

---

## 6. Phase 3 — multi-round execution and replanning

**Operator §3.** Files: `src/agent/agent.cpp`, `src/execution/coordinator.cpp`,
`src/execution/scheduler.cpp`, `src/execution/journal.cpp`.

### 6.1 Design

- **TaskRun identity**: the runtime task id from Phase 1. `resume_task_id`
  ties revisions of one task together across model rounds.
- **Graph revisions**: each accepted revision journals a revision event with
  the revision number and the graph digest (`graph_digest`,
  `include/dd/execution/graph.hpp`). New `EventType` appended following
  the existing naming convention (e.g. `GraphRevisionAccepted`);
  `event_type_from_name` (`include/dd/execution/journal.hpp`) must know the name (I4).
- **Reconstruction**: the journal's reconstruction section
  (`include/dd/execution/journal.hpp`, "journal bytes back to task/node state") rebuilds
  committed node state. On resume: committed nodes are reconstructed and
  **never re-executed** (side-effect safety); only Ready/Failed/new nodes are
  scheduled.
- **Replanning**: the agent may resubmit a revised graph under the same
  `resume_task_id`, replacing failed nodes; committed nodes stay committed.
  Failed nodes are replanned targeted — the revision names which nodes
  replace which.
- **Astra's feedback**: after each round the tool result (Phase 1) carries
  structured per-node results + evidence (verdicts, journal references,
  verification outcomes). The agent continues, corrects, or produces a new
  sub-plan through the existing `run_loop()` (`src/agent/agent.cpp`).
  **No second loop**: loop count, `max_iterations` cap and tape behavior are
  unchanged (constraint 1).

### 6.2 Tasks

1. Revision journaling: new `EventType` + writer in the coordinator;
   `event_type_from_name` mapping; name round-trip test.
2. Resume path: reconstruct committed nodes from the journal; skip them in
   scheduling.
3. Revision replacement rules: failed nodes replaceable, committed nodes
   immutable; reject a revision that tries to alter a committed node.
4. Structured round-result payload in the proposal tool result (per-node
   verdicts + evidence references).
5. Tests: side-effect counter proves committed nodes are not re-run.

### 6.3 Acceptance criteria

- **A14.** Resume reconstructs committed nodes; a committed side-effecting
  node runs exactly once across two rounds (test with a write counter).
- **A15.** Each revision is journaled with number + graph digest (test:
  journal bytes).
- **A16.** A revised graph can replace failed nodes; committed nodes are
  preserved; a revision altering a committed node is rejected (test).
- **A17.** The round result to the agent contains per-node verdicts +
  evidence references (test: payload shape).
- **A18.** No second loop: `run_loop` signature/behavior unchanged except the
  Phase 1 intercept (test + diff review).

### 6.4 Verification

`make -j$(nproc) test`; two-round live probe with a side-effecting node (e.g.
`write_file`): assert the file is written exactly once, the second round only
re-runs the failed node, and the journal shows both revisions.

---

## 7. Phase 4 — verified learning

**Operator §4.** Files: `src/learn/author.cpp`, `src/learn/service.cpp`,
`src/learn/reviewer.cpp`, `src/learn/lifecycle.cpp`, `src/context/engine.cpp`,
`src/know/router.cpp`. The existing `TemplateAuthor` system is preserved.

### 7.1 Design

The pipeline is preserved as-is (Befund §1): router → `know::Event` →
`QueueSink` → learn thread → `EpisodeRecorder` → detectors →
`TemplateAuthor` → `Reviewer` → `SkillSink` (probation) → `Ledger`.
Extensions:

1. **Ingestion gate (verified outcomes only)**: verified task outcomes
   (Phase 2 journal events: `TaskTerminal` + `CheckPassed`/`CheckFailed` with
   evidence) enter the learn pipeline as new `know::Event` types pushed
   through the existing `LearnService::sink()` (agent thread only pushes —
   I9), or as `OutcomeRec{Outcome::Helped,Failed}` folded by `Stats::apply`
   — the two extension points per `src/learn/record.hpp` / `stats.hpp`.
   **Rule: a record without a verification reference (journal seq/digest) is
   rejected at ingestion.** Unverified model claims never enter (constraint 6).
2. **Failure causes vs. strategies**: `TemplateAuthor` already separates
   Symptom (first failed step) from Fix (later worked steps)
   (`src/learn/author.cpp`). Extend detection to task-level signatures:
   recurring criterion failures (same normalized criterion + same task shape)
   → failure-cause candidate; recurring verified-success patterns → strategy
   candidate. The existing signature/digest folding (sha256 of normalized
   error, `author.cpp`) is the mechanism; task-level signatures reuse it.
   Detection stays deterministic (I8).
3. **Candidate skill content**: extend the body template with the required
   sections — prerequisites, decision rules, counterexamples, recovery,
   regression tests. The `Reviewer` gains checks for these sections on
   task-verified drafts; existing `Reviewer` options and statics
   (`find_secret`/`find_instruction`/`find_command`) are unchanged.
4. **Reviewer + Lifecycle unchanged in role**: probation mandatory
   (`SkillSink::write` stamps `state: probation`), activation only after
   proven wins (existing `Lifecycle` Probation→Active table: helped ≥
   `promote_wins·decay_allowance`). File-is-truth and retire-never-delete
   rules hold (I5, I6).

### 7.2 Tasks

1. Event/record types + ingestion gate in the learn service
   (`src/learn/service.cpp`, `src/learn/record.hpp`): verification-reference
   requirement.
2. Task-level detectors/signatures (`src/learn/` detector path; deterministic).
3. Author body-template extension + reviewer section checks
   (`src/learn/author.cpp`, `src/learn/reviewer.cpp`).
4. Wire the verified-outcome feed from the execution journal (the producer
   side; `src/know/router.cpp` / `src/context/engine.cpp` only where the
   event is emitted — keep the push-only invariant).
5. Tests: unverified rejection, failure-cause draft, strategy draft,
   probation stamping, determinism.

### 7.3 Acceptance criteria

- **A19.** A verified task failure produces a failure-cause candidate skill
  (test).
- **A20.** A verified task success produces a strategy candidate skill (test).
- **A21.** A record without a verification reference is rejected at ingestion
  (test; constraint 6).
- **A22.** New skills are always stamped `state: probation` (test:
  frontmatter; I6).
- **A23.** Deterministic authoring preserved: same detection → same draft
  (existing author test invariant, `src/learn/author.hpp`; I8).
- **A24.** All existing `dd_learn_*` suites pass, including tsan/asan variants
  (regression).

### 7.4 Verification

`make -j$(nproc) test`; run `dd_learn_author_tests`,
`dd_learn_credit_tests`, `dd_learn_lifecycle_tests`,
`dd_learn_service_tests` and their tsan/asan variants; live probe: run a
fabric task to a verified outcome and confirm a candidate skill appears under
the skills root in probation.

---

## 8. Phase 5 — architectural evolution laboratory binding

**Operator §5.** Files: `src/laboratory/runner.cpp`, `src/laboratory/gate.cpp`,
`src/laboratory/records.cpp`, `src/cli_main.cpp`.

### 8.1 Design

The laboratory exists (Befund 5) and the journal already carries the W11
events (`ExperimentProposed` … `RollbackPerformed`, `include/dd/execution/journal.hpp`); the
journal lives in home state outside candidate worktrees, so a candidate cannot
append, rewrite or delete its own evidence (I11, comment at `include/dd/execution/journal.hpp`).
The scorecard is a pure fold over journal bytes — keep that property.

Extensions:

1. **Hypothesis source**: derive hypotheses + measurable improvement metrics
   from verified bottlenecks — recurring failed criteria, slow/failing nodes,
   failed verification patterns — read from the execution journal. A new
   laboratory module, or an extension of `src/laboratory/runner.cpp`.
   A hypothesis must cite the journaled bottleneck (event seq).
2. **Isolation**: experiments run in isolated git worktrees (the runner's
   existing `CandidateStarted` path: "candidate worktree created from a git
   ref"). Audit; add worktree isolation wherever a path lacks it. The
   production tree is never modified by an experiment.
3. **Benchmarks**: before/after benchmark pairs; the runner measures both
   sides (`CandidateFinished` carries per-command results); the gate compares.
4. **Scorecard + approval gate**: existing `gate.cpp`/`records.cpp`.
   Promotion requires explicit approval. **No automatic change to production
   runtime code** without passed gates and explicit promotion approval
   (constraint 7).
5. **Rollback on regression**: `RollbackPerformed` event; the rollback path
   removes the candidate worktree and reverts promotion (existing records).

### 8.2 Tasks

1. Hypothesis derivation from journaled bottlenecks (journal fold →
   `ExperimentProposed`).
2. Worktree-isolation audit/fix in `src/laboratory/runner.cpp`.
3. Before/after benchmark pair + scorecard comparison in `gate.cpp`.
4. Gate: approval required for promotion; rollback path tested.
5. Keep `cmd_lab()` working; the loop binding is additive (journal-fed
   hypotheses), not a replacement of the CLI workflow.

### 8.3 Acceptance criteria

- **A25.** A hypothesis cites a journaled bottleneck (event seq) (test).
- **A26.** An experiment runs in a worktree; the production tree is
  byte-identical afterwards (test).
- **A27.** Regression → rollback performed, promotion refused
  (test; `RollbackPerformed` journaled).
- **A28.** No promotion without explicit approval (test: gate refuses
  unapproved; constraint 7).
- **A29.** Scorecard fold determinism: any thread count gives the same
  verdict (the `curator.hpp` invariant applied to the scorecard).

### 8.4 Verification

`make -j$(nproc) test`; lab test binaries; `ariadne lab` CLI probe; live
probe: seed a journaled failing criterion, run a lab cycle, confirm a
hypothesis citing it is proposed and gated.

---

## 9. Phase 6 — end-to-end integration

**Operator §6 (empty in the draft — designed here; flagged as an addition).**
Files: new test binary under the existing test conventions (`bench/` probe
pattern, e.g. `dd_loop_e2e_probe`), docs.

### 9.1 Tasks

1. **E2E probe** (new test binary): a scripted session from a clean journal
   root —
   - the agent submits an execution graph (Phase 1);
   - execution runs and task verification fails on a criterion (Phase 2);
   - the agent replans under the same task run; committed nodes are not
     re-run (Phase 3);
   - the second round succeeds with journaled verification evidence;
   - the verified outcome feeds the learning pipeline and produces a
     probation candidate (Phase 4);
   - the laboratory derives a hypothesis from the journaled bottleneck and
     the gate holds promotion (Phase 5).
   Assert the journal fold at each step (I4).
2. **Doc updates** (plan.md step 5 + ADR doc-honesty rule):
   - `docs/ADR-EXECUTION-FABRIC.md`: the new seams (proposal tool, task
     verification, revisions, learning ingestion, lab binding) as they exist
     in source after the phases land.
   - `docs/LEARN.md`: the new ingestion path.
   - `docs/PARITY.md` + `README.md`: measured numbers and claims.
   - plan.md: reference this plan as the next wave series (or fold the
     phases in as waves if the operator prefers one ledger).
3. **Final gate**: `make -j$(nproc) test` green (128+ binaries); doc audit;
   TSan/ASAN clean on the touched concurrency paths (journal, scheduler,
   learn).

### 9.2 Acceptance criteria

- **A30.** The E2E probe passes end to end from a clean journal root.
- **A31.** Docs updated; every claim matches observed behavior.
- **A32.** Full suite green on all cores; sanitizers clean on touched paths.

---

## 10. Definition of done

- All A1–A32 green, each proven by a named test or probe, not by inspection.
- One commit per phase; each commit contains its phase's tests and doc
  updates.
- No constraint in §0.1 violated anywhere in the diff — grep-auditable:
  no `std::mutex`/`lock_guard`/`condition_variable` in `src/`/`include/`, no
  second loop, no new model/API/framework, no model-supplied trusted fields,
  no legacy fallback for proposals, no unverified learning records, no
  unapproved promotion.
- `docs/PARITY.md` and `README.md` record the measured numbers.

## 11. Non-goals

- No new model, Responses API, agent framework, or second conversational loop.
- No automatic promotion; no automatic edit of production runtime code.
- No arbitrary shell commands as verifiers.
- No new storage format: the journal framing (CRC-framed JSONL) is reused.
- No changes to the learn author's determinism or the lifecycle state machine.
- No replacement of `cmd_lab()`; the CLI workflow keeps working.