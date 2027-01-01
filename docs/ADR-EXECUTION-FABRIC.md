# ADR — Execution Fabric

Status: accepted (W0 baseline audit, 2026-12-28).
Scope: the masterplan in ARIADNE_MASTERPLAN.md (operator copy, outside the
repo; waves W0–W11). This file is
the W0 record: the seams as they exist in source, the guarantees each wave must
establish, the tool inventory with current effect semantics, the persistence
boundaries, and the measured baseline.

## 1. Context

Ariadne today is one agent loop (`Agent::run`) with a registry-dispatched tool
batch, a knowledge router, a MazeMaker-backed plan ledger, and a context tape.
The masterplan turns the dispatch seam into an execution fabric: typed tool
contracts, validated execution graphs, a durable journal, independent
verification, and crash recovery — without a second conversational loop.

## 2. Seams as they exist (verified against source, 2026-12-28)

| Seam | Location | Current behavior |
|---|---|---|
| Tool batch scheduler | `src/agent/agent.cpp` (`should_parallelize`) | Policy-by-name: hard-coded `NEVER_PARALLEL`, `PARALLEL_SAFE`, `PATH_SCOPED` sets plus a path-overlap check. Effect semantics are not metadata. |
| One-result-per-call | `src/agent/agent.cpp` (`Agent::execute_tool_calls`) | Every call gets exactly one result: run, gate veto, cancellation, or bad-args error. This invariant is preserved by the fabric (masterplan §9.1). |
| Gate veto | `ToolGate` in `include/dd/agent/agent.hpp`, consulted in `execute_tool_calls` | Pre-execution veto, decided up front in call order. Stays as the early policy hook; durable authorization moves to the contract layer (W3/W7). |
| Registry dispatch | `src/tools/registry.cpp` (`ToolRegistry::dispatch`) | Resolves the handler and invokes it inside try/catch. No schema validation, no contract check, no capability check. |
| Tool entry | `include/dd/tools/tool.hpp` (`ToolEntry`) | name, toolset, schema, handler, availability, async/description/output metadata, dynamic schema overrides. No effect/retry/parallel/capability contract. |
| Knowledge triggers | `src/know/trigger.cpp`, `src/know/router.cpp` | Turn-start, shift, failure (`again >= 2 || family >= 2`), stall. Trigger planning is pure; I/O lives in the router. W2 extends these, not a second router. |
| Prompt composition | `src/know/prompt.cpp` (`PromptComposer`) | Composes harness/retrieval/workflow contracts around the static `agent.system_prompt`. W1 replaces the static prompt and adds an engineering-preflight section here. |
| Plan ledger | `src/context/plan.cpp` (`PlanLog`) | Revisions persisted in MazeMaker; session adoption and closure. Operator-visible ledger, not an execution DAG (masterplan §2.2). |
| Shell | `src/tools/shell.cpp` | Process-group execution, timeout, cancellation, bounded output, jobs. Denylist is a guard, not a sandbox — the ADR keeps that honesty rule (W9). |
| Concurrency | the AGENTS.md invariant | No `std::mutex`/`lock_guard`/`condition_variable` in `src/` or `include/`. Fixed-slot rings, atomics, `SnapCell`, futex parking, `flock` only. The journal (W5) must obey this. |
| Learn journal | `src/learn/` | Append-only, CRC-framed JSONL. The execution journal (W5) reuses this framing instead of inventing storage. |

## 3. Verified limitations motivating the waves

1. Parallel safety is a name list, not tool metadata (W3 replaces it only after parity tests).
2. Dispatch is not a schema-validation boundary; malformed-but-parseable args reach handlers.
3. `ToolEntry` declares no side effects; nothing can fail closed on an unknown effect.
4. The plan ledger is durable but not an executable dependency graph.
5. Retrieval success is measured in counts, not in opened-and-used evidence (W2).
6. The first unfamiliar engineering failure does not trigger targeted deep recall; the model can spend rounds rediscovering a stored fix (W2).
7. No execution journal exists: a crash between an external side effect and its recording leaves no durable answer (W5).
8. Verification is the model's own claim; nothing independently gates `SUCCEEDED` (W8).

## 4. Tool inventory — current effects and resource scopes

Built-in tools registered by the TUI home (`src/dd_tui.cpp`) and, in a reduced
set, by the headless agent (`src/dd_agent_main.cpp`) and delegate children
(`src/tools/delegate_tool.cpp`). MCP tools are discovered live and are not
listed here; their contract (W3) must be classified locally — remote metadata
is untrusted.

| Tool | Registered in | Current effect (proposed W3 class) | Resource scope today |
|---|---|---|---|
| `read_file` | TUI, headless, child | ReadOnly | path-scoped; fs tools reject `..` |
| `write_file` | TUI, headless, child | WorkspaceWrite | path-scoped |
| `edit_file` | TUI, child | WorkspaceWrite | path-scoped |
| `list_dir` | TUI, headless, child | ReadOnly | path-scoped |
| `run_terminal` | TUI, child | ProcessExecution | denylist guard only; NOT a sandbox; bounded output via `tool_output` config |
| `job` | TUI, child | ProcessExecution (management of started jobs) | jobs started by `run_terminal` |
| `find` | TUI, child | ReadOnly (local BM25F catalogue + MazeMaker pointers) | read-only knowledge |
| `skill_load` | TUI, child | ReadOnly (opens a skill card) | read-only |
| `skills_list` | TUI, child | ReadOnly | read-only |
| `todo` | TUI, headless, child | ExternalMutation (PlanLog revisions persist to MazeMaker) | session plan ledger |
| `delegate_task` | TUI, headless, child | ProcessExecution + ExternalMutation (fresh agent loop, LLM calls, child tools) | depth cap 2; child inherits wire config, denylist, ToolGate only |
| `view_image` | TUI, headless | ReadOnly + network (vision model call) | image path |
| `mazemaker_recall` / `mazemaker_think` / `mazemaker_get` | MCP (live) | ReadOnly + network | MazeMaker pod |
| `mazemaker_remember` | MCP (live) | ExternalMutation + network | MazeMaker pod |

Notes:
- `clarify` appears in `NEVER_PARALLEL` but is not registered by any current
  home; the set entry is inert. W3's contract metadata makes such drift visible.
- No tool currently declares idempotency, retry safety, or capability scope.
  All of the above are proposals for W3 classification, not existing behavior.

## 5. Persistence boundaries (verified)

| Store | Location | Durability today |
|---|---|---|
| Conversation tape | `<home>/state/` (payload tape, epochs) | append-only per epoch; rebase from named state at watermarks. Not task state. |
| Plan ledger | MazeMaker (`ariadne:plan:<session>:<rev>` nodes) | durable across sessions; revisions append-only. |
| Learning journal | `<home>/learn/` | append-only JSONL with framing/CRC; background writer. |
| Diagnostic log | `<home>/logs/harness.jsonl` | one bounded JSONL; rotation/loss must not corrupt state (masterplan §10). |
| Execution journal | — does not exist yet | W5 adds `<home>/execution/` with the learn framing. |

## 6. Baseline (measured 2026-12-28, this machine)

- `make`: all three products up to date and linking the current source groups
  (no `src`/`include` file newer than `build/ariadne`).
- `build/dd_agent_run_tests`: 84 passed, 0 failed.
- `build/dd_agent_tests` (loop) and `build/dd_agent_boundary_tests`: pass.
- Whole-target build model confirmed: `make test` cold ≈ 20–25 min;
  narrow targets build in one `g++` invocation each.
- `make doc-audit` is RED on main before this wave: 39 unresolved or drifting
  citations in docs/KNOWLEDGE.md, docs/LEARN.md, docs/PARITY.md and BLOG.md
  (anchor drift from recent line shifts in dd_tui.cpp, home.cpp, engine.cpp,
  ui.cpp, learn/service.hpp). The two W0 documents add no new violations.
  Re-pointing the drifted anchors is tracked as separate hygiene work, not
  bundled into a fabric wave.

## 7. Target guarantees (what the waves must make true)

- W1: the static prompt is an operating protocol; the composer stays the single
  source of dynamic tool/capability facts; composed prompt has no contradictions.
- W2: engineering tasks retrieve on first unseen failure, open pointers before
  acting, and record evidence use; recall counts are never proof of relevance.
- W3: every built-in tool declares effect/retry/parallel/capability metadata;
  dispatch validates arguments and fails closed on unclassified side effects.
- W4: no graph executes without passing validation; model proposals cannot
  author effect or capability metadata.
- W5: every consequential operation has a durable intent before its side
  effect; replay reconstructs the same state; torn tails are explicit.
- W6: scheduling is deterministic; one result per model tool call always.
- W7: TUI, headless and delegate children share one validated dispatch
  boundary; legacy path is explicit, never silent double-dispatch.
- W8: a task is `SUCCEEDED` only with independent acceptance evidence.
- W9: the harness can state honestly whether an operation ran sandboxed.
- W10/W11: causal trace answers "why did this run, what authorized it, what
  proved it"; candidates cannot change their own scorecard.

## 8. Consequences

- Positive: incorrect or unproven execution becomes detectable, bounded,
  recoverable; rediscovery of stored engineering knowledge becomes measurable.
- Cost: `ToolEntry` grows; dispatch gains a validation step; the journal adds
  I/O per consequential operation (bounded, classed by durability).
- Risk: whole-target builds make wide changes expensive — waves stay narrow.
- Rejected alternatives: a second orchestration loop (breaks the tape/prefix
  contract); a policy DSL (unbounded surface); a database layer for the journal
  (the learn framing is proven and lock-free-compatible).

## 9. Model proposals and verified outcomes

The agent intercepts `ariadne_submit_execution_graph` before registry dispatch.
It attaches the workspace, source revision, and grants from the runtime.
The execution coordinator accepts a proposal only with a durable journal.
Node checks use structured results and workspace file predicates. A build or
test is a graph operation with its own authorization, including when it is
declared as a verification node.

A revision event is synced before work begins. A resume keeps the task
journal locked through replay, validation, and execution. Every committed
definition must match its recorded digest. An unfinished operation with a
possible side effect requires operator recovery.

The scheduler checks journaled node commitments and workspace predicates,
records every criterion verdict, and syncs the terminal event before returning
its sequence. The tool result carries node and task evidence references.
The learning worker independently checks the terminal round before recording
a verified outcome. Lab proposals cite the source execution journal event.
Candidate and baseline benchmarks run in separate sandboxed worktrees.
Passing a scorecard is a prerequisite for explicit operator approval.
