# ARIADNE
### A native C++20 agent harness built to outgrow its own assumptions.

<p align="center">
  <img src="ariadne.png" alt="Ariadne" width="88%">
</p>

<p align="center">
  <strong>One native binary. A hardened execution fabric. A context data plane that knows when to forget.</strong><br>
  <em>Not another wrapper around a wrapper. A working systems substrate for agents that must survive contact with reality.</em>
</p>

<p align="center">
  <code>C++20</code> · <code>g++</code> · <code>Make</code> · <code>libcurl</code> · <code>OpenSSL</code> · <code>OpenMP</code> · <code>OpenAI / llama.cpp-compatible API</code>
</p>

---

## The thesis

Most agent stacks treat the transcript as the mind, the prompt as the architecture, and the framework as the product.

**Ariadne treats the run loop as the executable core, the execution fabric as an enforced trust boundary, the context window as a managed data plane, and memory as an external system with its own lifecycle.**

The model is replaceable. The inference endpoint is replaceable. The terminal is replaceable. Execution state, authority, durability, and evidence are not allowed to become accidental.

> Keep the working state explicit. Keep the hot path lean. Make every important claim measurable — and fail closed when a guarantee cannot be established.

**Quick orientation:** [`docs/OVERVIEW.md`](docs/OVERVIEW.md) — Ariadne from the inside out in one page.

---

## What's new in RC 0.3.0

Since v0.2.0, Ariadne evolved from a clean agent loop into a **hardened native execution substrate**:

- **Hardened Execution Fabric (`src/execution/`):**
  - **Authority & policy integrity:** Once-only `ToolGate::veto()` before supervised execution; zero self-issued grants. Trusted issuers (`operator`, `local_policy`, `parent_task`), non-empty scopes, symlink-aware path containment (live, relative, dangling, loops), endpoint/process scopes, cumulative budgets across batches, proposal grant stripping, and fail-closed refusal without unclassified sibling smuggling.
  - **Durable-before-effect WAL:** Framed, CRC32C-checked, SHA-256 hash-chained journal (`src/execution/journal.cpp`) with explicit `Durability::Sync` (`fdatasync`) barriers before consequential `WriteFs`/`Process`/`ExternalWrite` side effects, 128-bit `getrandom(2)` CSPRNG task IDs, non-blocking `flock(2)` single-writer locks, and torn-tail truncation/recovery (`NeedsRecovery` / `BlockedForOperator`).
  - **Honest operation outcomes & commit verification:** Structured `OperationOutcome` separating dispatch, tool-level success (flagging `{"error":...}`, `ok:false`, `isError:true`, non-zero `exit`), and independent `commit_gate()` verification (`Verifying → Verified → Committed`).
  - **Native Linux OS isolation (`src/execution/sandbox.cpp`):** Async-signal-safe post-fork supervised launcher enforcing checked downward-clamped `setrlimit`, `CLONE_NEWUSER|CLONE_NEWNET|CLONE_NEWNS`, `PR_SET_NO_NEW_PRIVS`, Landlock filesystem confinement, seccomp-bpf syscall + socket filtering, and credential-stripped environments — reporting exact enforced restrictions and failing closed when any required primitive is unavailable.
  - **Full runtime parity & adversarial suite:** Cancellation (`Esc` + `job_stop`), workspace, git HEAD `source_revision`, isolation profiles, and strictly attenuated child grants (`narrow_child_grants()`) propagate across TUI, headless agent, and `delegate_task` children, backed by TSan, ASan/UBSan, and real `fork()`+`SIGKILL` crash probes (`tests/execution_adversarial_test.cpp`).
- **Native Isolated Podman Desktop Integration (`src/desktop/`, `src/tools/desktop_tools.cpp`):**
  - Host-side lock-free `DesktopRuntimeClient` speaking [`ariadne-desktop`](https://github.com/ITERFORM/ariadne-desktop) `desktopd`'s binary-framed v1 Unix-domain socket protocol with zero host X11/Wayland dependencies.
  - Shared 11-tool factory wired into both `ariadne` and `ariadne-agent`, multimodal PNG `[[IMAGE ...]]` screenshot transport, `secret: true` payload redaction, action budgets, Execution Fabric contracts, and `/desktop watch` launching a read-only (`-ViewOnly`) viewer window beside the TUI.
- **Interactive TUI Session History & Step-by-Step Replay (`src/core/history.cpp`, `Tab::Sessions`):**
  - New `HISTORY` tab (`Alt-4` / `F4` / `/history` / `/sessions`) asynchronously parsing `<home>/logs/harness.jsonl` (and rotated `.1`) via lock-free `SnapCell` to scroll through every recorded session and step chronologically through turns, wire calls, KV-cache reuse, tool invocations, delegate children, and errors with structured + raw JSON inspection.
- **Engineering Knowledge Preflight & Agent Contract (`src/know/engineering.cpp`, `examples/ariadne/config.yaml`):**
  - Fact-derived `EngineeringQuery` built from active session state (workspace, files, symbols, plan, failing tool/error), immediate deep recall on first unfamiliar engineering failure, and permanent regression checks in [`docs/ACCEPTANCE-CORPUS.md`](docs/ACCEPTANCE-CORPUS.md).
- **Architectural Evolution Laboratory (`ariadne-skills lab`, `src/laboratory/`):**
  - Falsifiable hypotheses, detached candidate worktrees outside the repo, supervised corpus runs, content-addressed artifacts, pure-fold scorecards over journal bytes, and gated promotion/rollback.
- **Closed Autonomous Loop (W17, 2027-01):**
  - Planning → execution → verification → learning → laboratory. The agent proposes an execution graph through an internal tool, the existing execution fabric runs it, an independent verifier decides task success, the durable journal makes every round recoverable and replannable, verified outcomes feed the learning pipeline, and the evolution laboratory derives hypotheses from verified bottlenecks. No new conversational machinery — the loop closes around what already ships. See [`docs/PLAN-AUTONOMOUS-LOOP.md`](docs/PLAN-AUTONOMOUS-LOOP.md).

---

## Architecture at a glance

```mermaid
flowchart TB
    OP["Operator / TUI / CLI / Gateway"] --> SURFACES["Surfaces\nariadne · ariadne-agent · device gateway · cron"]
    SURFACES --> RUN["Agent::run — single execution loop"]

    RUN --> KNOW["Knowledge Router\nsrc/know/"]
    RUN --> TAPE["Context Engine\nsrc/context/"]
    RUN --> FABRIC["Execution Fabric\nsrc/execution/"]
    RUN --> WIRE["Inference Transport\nsrc/agent/http_llm.cpp"]

    KNOW --> LOCAL["Local BM25F Catalogues\nskills + curated cards"]
    KNOW --> MAZE["MazeMaker\nautonomous memory & graph"]

    TAPE --> EPOCH["Context Epochs\nstable prefix + watermark rebase"]
    EPOCH --> MAZE

    FABRIC --> GATE["ToolGate + Grant Validator\nissuer · scope · budget"]
    GATE --> WAL["Durable WAL Journal\nCRC32C · SHA-256 · fdatasync"]
    WAL --> EXEC["Scheduler + Unified Sandbox\nrlimits · ns · Landlock · seccomp"]
    EXEC --> VERIFY["commit_gate()\nindependent verification"]
    EXEC --> TOOLS["Tool Registry\nFS · shell · MCP · vision · delegate · desktop"]

    TOOLS --> DESK["Isolated Podman Desktop\nariadne-desktop UDS + -ViewOnly viewer"]
    WIRE <--> LLM["Inference Endpoint\nlocal limbo / llama.cpp / remote /v1"]

    RUN --> SOAK["Background Soak & Learn"]
    SOAK --> MAZE
    RUN --> LOG["harness.jsonl\nO_APPEND structured logbook"]
    LOG --> HIST["TUI HISTORY Tab\nSnapCell step-by-step replay"]

    style RUN fill:#241b38,stroke:#bf9cff,color:#fff
    style FABRIC fill:#361b2e,stroke:#ff6b9d,color:#fff
    style TAPE fill:#172b3b,stroke:#6dd6ff,color:#fff
    style MAZE fill:#20352b,stroke:#8be0a2,color:#fff
```

| Subsystem | Source | Responsibility |
|---|---|---|
| **Agent Runtime** | `src/agent/` | Single run loop, streaming wire, retry policy, turn lifecycle |
| **Execution Fabric** | `src/execution/` | Capability validation, durable WAL, deterministic scheduler, commit gate, native Linux sandbox, telemetry, causal traces |
| **Context Engine** | `src/context/` | Append-only payload tape, prefix-stable epochs, watermark rebasing, durable plan ledger |
| **Knowledge & Learn** | `src/know/`, `src/learn/` | Engineering preflight, BM25F local catalogues, MazeMaker recall, tripwire rules, probationary skill lifecycle |
| **Tools & Desktop** | `src/tools/`, `src/desktop/` | Filesystem, terminal, live MCP, multimodal vision, bounded `delegate_task`, Podman `desktopd` client |
| **TUI & History** | `src/ui*.cpp`, `src/dd_tui.cpp`, `src/core/history.cpp` | Lock-free cell-diff renderer, SIMD kernels, native markdown, interactive `HISTORY` step browser |
| **Local Stack & Lab** | `src/limbo/`, `src/laboratory/` | Local inference stack lifecycle/tuning (`ariadne limbo`) and journal-backed evolution lab (`ariadne-skills lab`) |
| **Gateway & Cron** | `src/gateway/`, `src/serve/`, `src/cron/` | Paired AES-GCM device gateway with replay protection, HTTP chat API, scheduled jobs |

---

## 1. Execution model and the hardened fabric

One loop — `Agent::run` (`src/agent/agent.cpp`) — drives the interactive TUI, the headless `ariadne-agent`, cron jobs, and every `delegate_task` child. There is no second orchestration engine hidden behind the UI.

```mermaid
sequenceDiagram
    autonumber
    actor Human as Operator
    participant Agent as Agent::run
    participant Know as Knowledge Router
    participant Tape as Context Engine
    participant LLM as Inference Wire
    participant Gate as ToolGate + Validator
    participant WAL as Durable WAL
    participant Exec as Sandbox / Tools
    participant Verify as commit_gate()
    participant Maze as MazeMaker

    Human->>Agent: Submit task
    Agent->>Know: Engineering preflight & retrieval
    Know-->>Agent: Skills, memory pointers, tripwires
    Agent->>Tape: Render / append epoch payload
    Tape-->>Agent: Stable prompt prefix + turn delta
    Agent->>LLM: Stream chat completion
    LLM-->>Agent: Reasoning & answer deltas / tool calls

    alt Tool batch requested
        Agent->>Gate: Once-only ToolGate::veto() + grant/scope/budget check
        alt Authorized under Execution Fabric
            Gate->>WAL: Append OperationIntent (fdatasync for side effects)
            WAL-->>Exec: Intent durable
            Exec->>Verify: Dispatch + structured OperationOutcome
            Verify->>WAL: CheckPassed + NodeCommitted (or NodeFailed)
            Verify-->>Agent: Bounded result + image parts (if any)
        else Refused / unauthorized / persistence error
            Gate-->>Agent: Fail closed (BlockedForOperator / structured refusal)
        end
        Agent->>Tape: Append tool results and continue loop
    else Final answer
        Agent-->>Human: Deliver response + telemetry
    end

    par Asynchronous close
        Agent->>Maze: Background soak + plan ledger revision
    end
```

### Execution Fabric state machine & guarantees

When `execution.fabric.enabled` is true, classified operations pass through `ExecutionCoordinator` (`src/execution/coordinator.cpp`), `accept_graph` (`src/execution/validate.cpp`), `Scheduler` (`src/execution/scheduler.cpp`), `Journal` (`src/execution/journal.cpp`), `run_sandboxed` (`src/execution/sandbox.cpp`), and `commit_gate` (`src/execution/verifier.cpp`):

```mermaid
stateDiagram-v2
    [*] --> Pending
    Pending --> BlockedForOperator : Untrusted, expired, out-of-scope, or over-budget grant / pre-effect WAL failure
    Pending --> IntentDurable : Authorized & OperationIntent durable (fdatasync for WriteFs/Process/ExternalWrite)
    IntentDurable --> Running : Dispatch (ToolRegistry or native Linux sandbox)
    Running --> NeedsRecovery : Process crash (SIGKILL) or post-effect WAL write/sync failure
    Running --> NodeFailed : Dispatch error, tool error envelope, or sandbox refusal/timeout
    Running --> Verifying : Dispatch + tool succeeded
    Verifying --> Verified : commit_gate() checks all pass
    Verifying --> NodeFailed : CheckFailed (invariant / runtime / result mismatch)
    Verified --> Committed : NodeCommitted persisted
    Pending --> Cancelled : External cancel (Esc / job_stop)
    Running --> Cancelled : External cancel
    Committed --> [*]
    NodeFailed --> [*]
    BlockedForOperator --> [*]
    NeedsRecovery --> [*]
    Cancelled --> [*]
```

- **Authorization cannot be bypassed or self-minted:** `Agent::execute_tool_calls()` evaluates `ToolGate::veto()` once up front and hands trusted `fabric_grants` (`operator`, `local_policy`, `parent_task`) into the coordinator. Proposals have any embedded `grants` stripped before validation. Empty scopes, path traversal, and symlink escapes (live, relative, dangling, and loops) are rejected. Cumulative budgets persist across batches. Unclassified tools (such as arbitrary MCP verbs) decline cleanly to legacy execution only after any classified siblings in the same batch are independently verified.
- **Durable intent before side effects:** Consequential operations (`WriteFs`, `Process`, `ExternalWrite`) require `Durability::Sync` (`fdatasync`) on `OperationIntent` before dispatch. Every `Journal::append()` return is checked; write or sync failure fails closed before side effects or marks `NeedsRecovery` afterward. Task IDs use 128-bit `getrandom(2)` CSPRNG bytes + monotonic counters; journal directories are protected by non-blocking `core::FileLock` (`flock(2)`).
- **Honest outcomes and independent commit verification:** Valid JSON does not mean success — `tool_result_has_error()` flags `{"error":...}`, `ok:false`, `isError:true`, and non-zero `exit`. `Verifying → Verified → Committed` runs real `commit_gate()` predicates (`result:ok`, `invariant:file_exists`, `file_contains`, `value_in_range`, and supervised `runtime_verifier` with workspace + `expected_pattern`).
- **Native Linux OS isolation (`src/execution/sandbox.cpp`):** Both `run_terminal` (under `Restricted`/`Sandboxed` profiles or profiled `process.spawn:*` grants) and command verifiers share one async-signal-safe post-fork launcher enforcing checked downward-clamped `setrlimit`, `CLONE_NEWUSER|CLONE_NEWNET|CLONE_NEWNS`, `PR_SET_NO_NEW_PRIVS`, Landlock filesystem confinement, seccomp-bpf syscall + socket-family filters, and credential-stripped environments. Actual enforced flags are reported back via an `O_CLOEXEC` status pipe; if any required primitive cannot be established on the host, execution refuses before `exec` rather than silently downgrading.

---

## 2. Context engineering: a managed data plane

A large context window is temporary working capacity, not a memory architecture.

Ariadne's Context Engine (`src/context/`) treats the prompt as an append-only **context tape** organized into **epochs** so the inference backend's KV / prefix cache stays warm across turns and tool rounds.

```mermaid
flowchart LR
    START["New epoch"] --> RENDER["Render once\nwith hygiene layers"]
    RENDER --> PREFIX["Stable serialized prefix"]
    PREFIX --> APPEND["Append new messages\n& bounded tool results"]
    APPEND --> KV["Inference KV / Prefix Cache"]
    KV --> CHECK{"Watermark crossed?"}
    CHECK -- "No" --> APPEND
    CHECK -- "Yes" --> PREWARM["Prewarm next epoch\nbetween turns"]
    PREWARM --> REBASE["Rebase from named state"]
    REBASE --> RENDER

    MAZE["MazeMaker recall"] --> REBASE
    PLAN["Plan ledger anchor\nariadne:plan:session:rev"] --> REBASE
    TAIL["Protected live tail"] --> REBASE
```

### Design invariants

- **Render once, append thereafter:** Within an epoch, every previous request stays an exact byte-level prefix of the next.
- **Rebase from explicit state, no summarizer required:** A rebase reconstructs working context from the current question, rebase anchor, current-turn ledger, one recall, and a protected recent tail rather than depending on a lossy generated summary.
- **Protect active work:** Older complete tool exchanges yield before the newest working group.
- **Count every cut:** Tool-output bounds (`tool_output.*`) and context cuts report dropped bytes/lines and continuation offsets (`next_offset`, `[truncated: N of M bytes dropped]`).
- **Endpoint capabilities are read, not assumed:** Multimodal image parts ride the wire only where the server supports vision; elsewhere `drop_image_parts()` replaces them with an explicit digest marker while keeping references on the tape. Watermarks scale against the server's reported KV pool (`/props`), not a hardcoded guess.
- **Separate live machine state from memory:** Commands report current system facts; external memory reports prior experience.

---

## 3. Knowledge routing, MazeMaker, and learning

Ariadne separates what the agent currently observes, what should be retrieved for the active task, and what outlives the session.

```mermaid
flowchart TD
    TRIG["Turn start · first engineering failure · shift · stall"] --> QUERY["Bounded EngineeringQuery\nworkspace · files · symbols · error · plan"]
    QUERY --> LOCAL["Local BM25F Catalogues\nskills + curated cards (2–5 µs)"]
    QUERY --> MAZE["MazeMaker Deep Recall\nautonomous ranking · consolidation · superseding"]
    LOCAL --> POLICY["Evidence & refusal policy"]
    MAZE --> POLICY
    POLICY --> OFFER["Offer pointers + open top hits"]
    OFFER --> EXEC["Agent execution"]
    EXEC --> LEARN["Background learning journal\npriors · probationary drafts · tombstones"]
    LEARN --> LOCAL
    EXEC --> SOAK["Background memory soak\n& revisioned plan ledger"]
    SOAK --> MAZE
```

- **Local catalogues (`src/know/`):** Weighted BM25F over local skill trees, external skill dirs, MazeMaker skill cards, and curated memory cards. Offers pointers rather than dumping the whole catalogue into every prompt; frequently offered but unopened cards are throttled by the refusal guard.
- **MazeMaker external memory:** MazeMaker is not passive static storage — it maintains the persistent semantic memory graph, consolidates and ranks sharper while idle (NREM/REM dreaming, superseding, fact extraction), and answers deadline-bounded deep recall queries. Every plan state is persisted as a revisioned node (`ariadne:plan:<session>:<rev>`) so unfinished multi-step work outlives windows, restarts, and sessions.
- **Engineering preflight (`src/know/engineering.cpp`, `src/know/trigger.cpp`):** Builds a bounded query from real session facts and triggers immediate deep recall on a first unfamiliar compiler, parser, protocol, or runtime failure so solved contracts are consulted and cross-checked against live source instead of guessed from scratch.
- **Learning lifecycle (`src/learn/`):** Records offers vs. openings, refines retrieval priors, and can draft probationary skills from fixed failures with full provenance and tombstone retirement. Model-edited skills are protected from blind draft overwrite.
- **One composed prompt voice (`PromptComposer`):** Combines the workflow contract (`agent.contract`), operator system prompt, retrieval contract, catalogue map, and optional `brief.md`. MCP server instructions are controlled via `mcp_servers.<name>.instructions` (`harness`, `verbatim`, or `off`).

---

## 4. Native lock-free concurrency and the TUI

Ariadne's terminal UI (`src/ui.cpp`, `src/ui_simd.cpp`, `src/ui_grammar.cpp`, `src/ui_markdown.cpp`, wired in `src/dd_tui.cpp`) is a render-thread-owned cell canvas with minimal-diff truecolor ANSI blitting — not a repaint loop.

```mermaid
flowchart LR
    AGENT["Agent Thread"] -->|fixed-slot publish| RING["SlotRing 256\nlifecycle events"]
    AGENT -->|monotonic bytes + len| BUF["LiveBuf\nproducer-owned stream"]
    WORKERS["Delegate / Cmd Workers"] --> RING
    LOGFILE["harness.jsonl (+ .1)"] -->|async background parse| SNAP["SnapCell HistoryIndex\nlock-free snapshot"]

    RING --> SCENE["Render-thread Scene\nChat · C++ · Agents · HISTORY · Options"]
    BUF --> SCENE
    SNAP --> SCENE

    SCENE --> CANVAS["16-byte Cell Canvas\nMarkdown · Grammar · WCAG"]
    CANVAS --> DIFF["SIMD Frame Diff\nAVX-512 · AVX2 · Scalar"]
    DIFF --> TERM["Changed Terminal Cells\nsynchronized output"]
```

### Concurrency invariant

`src/` and `include/` contain **no `std::mutex`, `std::lock_guard`, `std::unique_lock`, `std::scoped_lock`, or `std::condition_variable`**. Every cross-thread hand-off uses fixed-slot rings (`core::SlotRing`), producer-owned stream buffers (`LiveBuf`), immutable snapshots (`core::SnapCell`), atomic bucket marks (`core::MarkSet`), futex parking (`core::park`), and atomic interrupt flags. The only locks in the codebase are kernel-level `flock(2)` file locks (`include/dd/core/fslock.hpp`, gateway store, execution journal single-writer lock) protecting files across processes off the hot path.

### Interactive TUI features & tabs

Switch tabs with **`Alt-1`…`5`**, **`F1`…`F5`**, clicking the top border, or `/tab`:

| Tab | Key | Purpose |
|---|---|---|
| **⟁ ARIADNE** | `Alt-1` / `F1` | Live conversation: native markdown (headings, tables, alerts, fenced code), streamed reasoning/answer cards, tool accounting, ⧉ one-click copy on every box/code block, clipboard paste (`Ctrl-V` / middle-click), mid-turn steering |
| **C++** | `Alt-2` / `F2` | Live engine `/slots` and `/metrics`, tokens/sec sparkline, KV pool, context tape watermarks, and ring telemetry |
| **AGENTS** | `Alt-3` / `F3` | Live wall of all `delegate_task` child lanes (tiles or list; click a tile to zoom) |
| **HISTORY** | `Alt-4` / `F4` | Interactive Session History & Step-by-Step Replay browser over `harness.jsonl` (+ `.1`): scroll every session, dive inside, step one event at a time (`↑↓`/`jk`), jump turns (`←→`/`[]`), filter (`f`: `ALL`/`TURNS`/`TOOLS`/`ERRORS`), toggle raw JSON (`d`/`Enter`), copy (`c`), `/resume` (`r`), async reload (`R`) |
| **OPTIONS** | `Alt-5` / `F5` | Live verbosity, reasoning view, sidebar visibility, Agents layout, and theme skin slider (WCAG contrast-reconciled palettes; syntax colours loaded at runtime from `skills/highlight.yaml`, patch colour scoped to hunk headers via `hunk_contract`) |

### Operational slash commands

| Command | Purpose |
|---|---|
| `/history [id]` · `/sessions` | Open the interactive Session History & Step-by-Step Replay tab (optionally jumping into `<id>`) |
| `/desktop [status\|watch\|snapshot]` | Inspect isolated Podman desktop status, open the read-only `-ViewOnly` viewer window, or probe a snapshot |
| `/context` · `/rebase` | Inspect context epoch, KV reuse, maze/soak counters, or trigger explicit rebase |
| `/resume [id\|last]` · `/retry` | Resume a session and its maze plan ledger, or re-ask the last prompt |
| `/plan` · `/tools [name]` · `/turns N` | Inspect todo plan, tool documentation/schemas, or max turns |
| `/effort` · `/reasoning` · `/skin` | Adjust reasoning effort/display view or switch palette live |
| `/verbose` · `/log` | Move deck + logbook verbosity together (`/verbose`) or logbook level alone (`/log`) |
| `/learn` · `/mcp` · `/<server>` | Pin recent work for skill learning; list or invoke live MCP servers directly |
| `/clear` · `/interrupt` · `/quit` | Start a new session, interrupt active work, or exit cleanly |

At `/verbose full`, every LLM call renders a `Kind::Wire` accounting line showing HTTP status, retry count, wall wait, prompt/cached/output tokens, context epoch, tape size, ledger revision, rebase count, and actionable response headers.

---

## 5. Ariadne's desk — isolated native Linux desktop

Rather than hijacking the operator's cursor or wrapping a browser in scripts, Ariadne connects to her own persistent, isolated Linux desktop ([`ariadne-desktop`](https://github.com/ITERFORM/ariadne-desktop)) inside rootless Podman.

```mermaid
flowchart LR
    subgraph HOST["Host Machine"]
        ARI["ariadne / ariadne-agent\nDesktopRuntimeClient + 11 tools\n(zero host X11/Wayland deps)"]
        VIEW["TigerVNC Viewer\nvncviewer -ViewOnly\n(read-only glass wall)"]
    end

    subgraph POD["Rootless Podman Pod (sealed from host X11 / Wayland / SSH / home)"]
        DD["desktopd [PID 1]\nC++20 daemon"]
        X["Xvfb :0 + i3 WM\nD-Bus + allowlisted apps"]
        VNC["x11vnc\n127.0.0.1:5900"]
        DD <-->|"i3 IPC · XTEST · MIT-SHM PNG"| X
        X --> VNC
    end

    ARI <-->|"AF_UNIX framed v1 protocol\nJSON metadata + binary PNG"| DD
    VNC -.->|"read-only stream"| VIEW

    style ARI fill:#241b38,stroke:#bf9cff,color:#fff
    style DD fill:#172b3b,stroke:#6dd6ff,color:#fff
    style VIEW fill:#20352b,stroke:#8be0a2,color:#fff
```

- **Host-side integration (`src/desktop/client.cpp`, `src/tools/desktop_tools.cpp`):** Dormant unless `desktop.enabled: true` **and** `desktopd` answers on the configured Unix socket (`~/.local/share/ariadne-desktop/run/desktop.sock` or `$DESKTOPD_SOCKET`). Refuses `allow_host_display: true` and non-loopback VNC hosts at config load.
- **11 native tools (toolset `desktop`, deferred via `tool_search`):** `desktop_status`, `desktop_snapshot`, `desktop_launch`, `desktop_focus`, `desktop_click`, `desktop_type`, `desktop_key`, `desktop_scroll`, `desktop_wait`, `desktop_close`, `desktop_clipboard_set`.
- **Eyes before hands:** `desktop_snapshot` transports PNG frames over the binary channel directly into `Message::images` (`[[IMAGE <sha256> image/png <base64>]]`) while keeping valid JSON metadata (`capture_id`, `revision`, window geometry) for freshness-grounded clicks and scrolls.
- **Watch behind glass:** `/desktop watch` spawns a detached `vncviewer -ViewOnly` window so humans can watch Ariadne operate her desktop without interfering. `desktop_type` with `secret: true` never echoes or logs secret payloads.

---

## 6. Inference, sub-agents, and trust boundaries

### Bring your own engine & `ariadne limbo`

Ariadne speaks standard OpenAI-compatible `/v1` streaming (`src/agent/http_llm.cpp`, `src/agent/chat_stream.cpp`, `src/agent/retry.cpp`) to local llama.cpp, Strata, or Limbo servers, or remote providers.

- **Stream termination & safe retries:** A turn ends at the SSE `done()` terminator rather than EOF (keeping HTTP keep-alive servers from stalling). Retries run only while zero deltas have been emitted, on refused connects, pre-response cuts, and `408`/`429`/`5xx` via a bounded rate ladder honoring `Retry-After` up to `retry_after_cap_ms` (per pause) and `retry_after_total_ms` (per call). A `200` upstream-error body before the first token gets one automatic retry. Once output has reached the caller, the call is never replayed.
- **Reasoning effort vs. thinking budget:**

| Config | On the wire | Behavior |
|---|---|---|
| `agent.reasoning_effort` absent | *(omitted)* | Endpoint chat template default; no cap injected |
| `agent.reasoning_effort: off` | `reasoning_effort: "none"` | Thinking disabled (llama-server & Strata spelling) |
| `agent.reasoning_effort: low`…`ultra` | `reasoning_effort: <level>` | Validated against endpoint-offered levels (`Endpoint::efforts()`) |
| `agent.thinking_budget: N > 0` | `reasoning_budget_tokens: N` (engine calls only) | Caps native engine calls; never injected into remote `/v1` APIs |

- **Provider routing (`model.extra`):** Merged into the request JSON *before* the harness's own fields (`model`, `messages`, `stream`), so custom provider fields (e.g. OpenRouter `provider.only` + `allow_fallbacks: false`) pass through without overriding harness control.
- **App attribution:** On providers that file usage by app (OpenRouter), Ariadne sends `HTTP-Referer`, `X-OpenRouter-Title`, and `X-OpenRouter-Categories` (configurable via `model.referer` / `app_title` / `app_categories` / `attribution: off`); local endpoints receive none.
- **Local stack (`ariadne limbo`, `src/limbo/`):** Manages local inference servers (`setup`, `start`, `stop`, `restart`, `pause`, `resume`, `status`, `logs`, `command`, `watch`, `bench`, `tune [main|afe]`, `afe`), including GPU architecture detection (`nvcc` / CUDA ≥ 12 for [Limbo](https://github.com/ITERFORM/Limbo)), single-model VRAM discipline for MazeMaker's AFE extractor, and `make tune-probe`.

### Sub-agents (`delegate_task`)

`delegate_task` (`src/tools/delegate_tool.cpp`) spawns focused child `Agent::run` loops (1 child or up to 3 concurrently, depth capped at 2, default 50 iterations, blocking or background depot jobs via `action: start|status|wait|collect|kill|list`):

- **Explicit inheritance:** Copies wire config (with `on_wait` unset and `quiet_mode` set so children never touch the parent TUI), shell denylist, `ToolGate`, workspace/source revision, isolation profile, external cancellation (`Esc` + `job_stop`), and strictly attenuated Execution Fabric grants (`narrow_child_grants()` with issuer `"parent_task"`, stripped `ext.write` & disallowed toolsets, workspace-scoped, remaining budget only).
- **Isolated state:** Fresh transcript, tool registry, and todo ledger; only a structured summary JSON returns to the parent.

### Tooling and trust boundaries

| Surface | Actual guarantee |
|---|---|
| **Filesystem** | `read_file`, `write_file`, `edit_file`, `list_dir` perform real I/O, reject `..`, and account for every cut |
| **Terminal (legacy / `Full` profile)** | Denylist-guarded child process — **not a sandbox** |
| **Terminal & verifiers (`Restricted`/`Sandboxed`)** | Native Linux `setrlimit` + `CLONE_NEWUSER\|NET\|NS` + `PR_SET_NO_NEW_PRIVS` + Landlock + seccomp-bpf + credential-stripped env; fails closed when unavailable |
| **Isolated Desktop** | Rootless Podman (`ariadne-desktop`) over `AF_UNIX`, sealed from host X11/Wayland/SSH/home; read-only viewer by default |
| **MCP** | Live discovery with SHA-256 schema caching, URL safety checks, bounded output |
| **Vision** | `view_image` (magic-header sniffed JPEG/PNG/GIF/WebP) + `desktop_snapshot` (PNG) lifted into `Message::images` with SHA-256 digests |
| **Device Gateway** | Identity before body parsing (`status`/`health` public; all other commands authz-checked before JSON parse); `MarkSet` single-use handshake nonce replay protection |
| **Secrets & Logs** | Key-like tokens redacted from tool output; `desktop_type(secret=true)` redacted from replies and `harness.jsonl` |

---

## 7. Architectural evolution: the laboratory

`ariadne-skills lab` (`src/cli_main.cpp`, `src/laboratory/`) turns architectural experimentation into an auditable journaled lifecycle:

```mermaid
flowchart LR
    PROP["lab propose\nfalsifiable hypothesis + metric"] --> START["lab start id --ref\ndetached candidate worktree"]
    START --> RUN["lab run id --corpus\nsupervised shell + artifact hashes"]
    RUN --> GATE["lab gate id --corpus\npure journal fold → scorecard"]
    GATE --> DEC{"Within baseline\n& checks pass?"}
    DEC -- "Yes" --> PROM["Promote + journal decision"]
    DEC -- "No" --> ROLL["lab rollback\nremove worktree; evidence survives"]
```

The candidate worktree lives outside the repository and holds no handle on its own evidence. Scorecards are pure folds over the append-only journal bytes (`include/dd/laboratory/`, verified by `tests/laboratory_test.cpp` and acceptance corpus cases K & L).

---

## 8. Measurements, not mythology

All numbers below are environment-specific measurements recorded in this tree — not universal guarantees. Reproduce them on your hardware, model, and config before comparing.

| Experiment | Recorded result |
|---|---:|
| Context tape reuse (Strata, Qwen3.8-Flash-Next IQ1_M, 11 calls / 3 turns) | 88% |
| First call after prewarmed epoch rebase (same setup) | 99.1% |
| Tool-output envelope (`grep -R TODO`, 1,009,800 B output) | 12,944 prompt tokens avoided / call |
| `edit_file` vs full rewrite (two-place edit, 129-line file) | −22,277 net tokens |
| TUI hand-off allocations (200 streamed deltas: fixed-slot vs old queue) | 0 vs 214 |
| Knowledge tokenizer throughput (Ryzen 7 3800X) | 33 → 80 MB/s |
| Local BM25F skill search | 2–5 µs |
| Index build (3.7k curated memory cards / 467 skills) | 80 → 20 ms / 112 → 40 ms |
| Clean container builds (`make all` + `install-all`, 2026-12-01) | Ubuntu 24.04 (GCC 13.3): 195 s · Debian 13 (GCC 14.2): 207 s |

---

## 9. Build, run, and configure

### Requirements

Linux, `g++` (C++20), GNU Make, `libcurl`, `OpenSSL` (`-lssl -lcrypto`), OpenMP (`apt install git make g++ libcurl4-openssl-dev libssl-dev`), and an OpenAI-compatible inference endpoint. Optional: `mold` (used automatically), `vncviewer` (TigerVNC) for `/desktop watch`.

### Build & test

```bash
make                        # build/ariadne, build/ariadne-agent, build/ariadne-skills
make build/ariadne          # fast loop: TUI binary only
make -j$(nproc) test        # build + run all test binaries in parallel
make tsan                   # ThreadSanitizer twins (TSAN_BINS, halt_on_error=1)
make doc-audit              # verify product wiring, fence balance, and path:line citations
make install                # build everything (all three binaries + every test binary), install all three into ~/ariadne, seed config via --init
make install-all            # alias of install
```

On compilers not tested in development (e.g., GCC 12 header false positives), pass `make WERROR=`. Isolated build trees use `make BUILD=build-exp ...`.

### Run

```bash
# Interactive TUI
build/ariadne --init        # creates config.yaml & runtime dirs in the selected home (never build/)
build/ariadne

# Headless single-turn agent
build/ariadne-agent path/to/config.yaml -- "Explain this codebase"
printf '%s\n' 'List files in /tmp/' | build/ariadne-agent

# Skill catalogue & evolution laboratory
build/ariadne-skills list
build/ariadne-skills lab status
```

### Configuration & environment overrides

Reference config: `examples/ariadne/config.yaml` (embedded verbatim into generated `src/core/default_config.cpp`). One structured logbook writes to `<home>/logs/harness.jsonl` (see [`docs/LOGGING.md`](docs/LOGGING.md)).

| Variable | Purpose |
|---|---|
| `DD_BASE_URL` | Override `model.base_url` (must end in `/v1`) |
| `DD_MODEL` · `DD_API_KEY` | Override model identifier / API key |
| `DD_MAX_TURNS` | Override `agent.max_turns` |
| `DD_WIRE_ATTEMPTS` · `DD_WIRE_BUDGET_MS` | Retry send cap and wall-clock ladder budget |
| `DD_WIRE_CAP_MS` · `DD_WIRE_TOTAL_MS` | Per-pause and per-call `Retry-After` ceilings |
| `DD_TAPE_LOG` · `DD_FAST_LAYER` | Context-tape accounting log / fast-layer watermark override |
| `DD_NO_SOAK=1` | Disable MazeMaker writes while retaining recall |
| `DD_LOG` · `DD_VERBOSE` | Override logbook level / TUI verbosity |
| `DD_TUI_MOUSE=0` | Return mouse handling to the terminal |
| `DESKTOPD_SOCKET` | Override `ariadne-desktop` Unix-domain socket path |

---

## 10. Repository structure & honest boundaries

```text
.
├── src/
│   ├── agent/       # Single run loop, streaming wire, retry ladder, tape window
│   ├── execution/   # Execution Fabric: graph, validator, WAL journal, artifacts, scheduler, coordinator, verifier, Linux sandbox, telemetry, traces
│   ├── context/     # Context engine, epochs, rebase, MazeMaker client, durable plan ledger
│   ├── desktop/     # Host-side AF_UNIX client & config for ariadne-desktop (desktopd)
│   ├── tools/       # Filesystem, shell, MCP, vision, delegation, desktop tools, contracts
│   ├── know/        # Knowledge router, engineering preflight, BM25F catalogues, tripwires
│   ├── learn/       # Background learning journal, priors, probationary skill lifecycle
│   ├── laboratory/  # Architectural evolution: hypothesis, worktree runner, scorecard fold, gate
│   ├── limbo/       # Local inference stack (setup, start/stop, tune, bench, AFE)
│   ├── gateway/     # Paired AES-GCM device gateway, identity, replay protection, relay
│   ├── serve/ net/  # HTTP chat API and URL safety
│   ├── cron/        # Scheduled job storage and execution
│   ├── core/        # Config, YAML/JSON, home resolution, logbook, history parser, lock-free primitives
│   └── ui*.cpp      # Cell-diff TUI, SIMD kernels, runtime syntax grammar, native markdown
├── include/dd/      # Headers matching src/
├── tests/           # Standalone CHECK-style test binaries + ASan/TSan/crash probes
├── mk/              # Per-subsystem Makefile fragments
├── docs/            # Deep dives: OVERVIEW, ADR-EXECUTION-FABRIC, ACCEPTANCE-CORPUS, KNOWLEDGE, LEARN, LOGGING, PARITY
├── examples/        # Reference configuration (examples/ariadne/config.yaml)
├── bench/           # doc_audit.py and replay/measurement corpora
└── installer/       # Standalone native C++ installer
```

### Known boundaries

- AVX-512 kernels compile cleanly but remain unverified on AVX-512 hardware in the recorded environment.
- Legacy `run_terminal` (fabric disabled or `Full` profile) is denylist-guarded, **not** sandboxed; OS isolation requires the Execution Fabric's `Restricted`/`Sandboxed` profiles (or the Podman desktop).
- `ariadne limbo` orchestrates local inference servers; weights and external engine sources live outside this repository.
- Being present in `src/` does not mean linked into a product binary — `make doc-audit` derives exact reachability directly from `Makefile` and fails on any mismatch.

**Ported but not wired.** `src/agent/` (backend_kind, classification, kv_watermarks, message_sanitization, payload_tape, prompt_cache_boundary, prompt_caching, retry_utils, ssl_guard), `src/core/` (sha1), `src/gateway/` (authz_mixin, channel_directory, hooks, mirror, pairing, platform_registry, sticker_cache), `src/tools/` (audio_container, binary_extensions, browser_camofox_state, budget_config, debug_helpers, delegation_output_schema, env_passthrough, osv_package_parse, schema_sanitizer, threat_patterns, tool_backend_helpers, website_policy) — 29 of 162 `.cpp` files, each with a reason in the plan file under "Not in this plan", and each covered by its own suite in `tests/` instead of a product binary.

---

## Philosophy

> **Do not worship the frontier. Instrument it.**

A transcript is a representation, not a mind.  
A context window is working capacity, not persistent memory.  
A tool is not sandboxed because its command was inspected.  
A retry is not safe merely because a request failed.  
A desktop is not an agent's environment because a script hijacked the human's mouse.  
A ported file is not a feature until the execution path reaches it.  
A benchmark is a question, not a verdict.

**Build the substrate. Enforce the boundaries. Measure the frontier. Keep the system understandable.**

---

<p align="center">
  <strong>ARIADNE</strong><br>
  Native C++20 Agent Harness · Part of <a href="https://github.com/ITERFORM">ITERFORM</a>
</p>
