#pragma once
// W7 — the execution coordinator: the seam between the agent's tool-call batch
// and the execution fabric. The coordinator adapts a batch of tool calls into a
// validated graph, runs it through the Scheduler, and maps the results back to
// the call order. When the fabric is disabled, a tool is unclassified, or the
// batch cannot be validated, the coordinator declines and the legacy path runs.
//
// The coordinator is the single dispatch boundary: TUI, headless and delegate
// children all go through it. No double-dispatch: a call is either run by the
// fabric or by the legacy path, never both.
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "dd/core/json.hpp"
#include "dd/core/message.hpp"
#include "dd/execution/graph.hpp"
#include "dd/execution/sandbox.hpp"
#include "dd/execution/scheduler.hpp"
#include "dd/execution/validate.hpp"
#include "dd/tools/contract.hpp"
#include "dd/tools/registry.hpp"

namespace dd {
namespace execution {

class ArtifactStore;  // dd/execution/artifact.hpp; pointer-only in this header

struct CoordinatorOptions {
    // The feature flag. When false, the coordinator declines and the legacy
    // path runs. This is the rollback lever during rollout.
    bool enabled = false;
    // The concurrency cap for the Scheduler. 1 means strictly serial.
    std::uint32_t max_parallel = 1;
    // The workspace the task runs in.
    std::string workspace;
    // W16: git commit / source revision of the workspace, carried into every
    // task graph and journal OperationIntent record.
    std::string source_revision;
    // W12: the trusted capability grants this batch may exercise. The
    // coordinator is NOT an issuer: it consumes these grants as given by the
    // trusted policy authority (the agent's fabric_grants) and never mints
    // its own. When a classified batch lacks a valid grant, the coordinator
    // FAILS CLOSED (handled=true, refused=true) and never falls back to the
    // unsupervised legacy path. Empty means only capability-free (read-only)
    // batches can run.
    std::vector<CapabilityGrant> grants;
    // W12: optional persistent per-grant usage counters (parallel to grants),
    // owned by the driving thread. Enforces grant budgets across batches.
    std::vector<std::uint64_t>* grant_usage = nullptr;
    // W12: pre-computed ToolGate decisions (parallel to `calls`), decided once
    // up front by Agent::execute_tool_calls() before either fabric or legacy
    // runs. When sized to calls.size(), the coordinator consumes these verbatim
    // and never calls veto_fn again (so once-only tripwires never fire twice).
    std::vector<std::optional<std::string>> pre_vetoed;
    // W12: pre-execution gate fallback for standalone callers that do not pass
    // pre_vetoed. Consulted before dispatch; vetoed calls are never executed.
    std::function<std::optional<std::string>(const core::ToolCall&)> veto_fn;
    // W10: the durable trace. When journal_dir is set, every fabric task gets
    // its own journal directory under it (<journal_dir>/<task id>/) — the
    // journal is single-writer, and two tasks never share a writer. If opening
    // the journal fails, the coordinator FAILS CLOSED (never runs unpersisted,
    // never falls back to legacy). When artifact_dir is set, results above
    // artifact_threshold_bytes are stored content-addressed and the journal
    // carries the hash reference. Both empty: unpersisted mode.
    std::string journal_dir;
    std::string artifact_dir;
    std::uint64_t artifact_threshold_bytes = 256u << 10;
    // W10: bounded resource-aware scheduling passed through to the Scheduler.
    // May only clamp max_parallel down; see ResourceGate.
    ResourceGate gate;
    // W15: minimum OS isolation profile for run_terminal process execution.
    // A profiled grant ("process.spawn:restricted" or "process.spawn:sandboxed")
    // also elevates to that profile automatically; when isolation is required
    // and cannot be enforced by the host, execution fails closed.
    ExecutionProfile process_profile = ExecutionProfile::Full;
    // Optional sandbox options override (timeout, max output, fault injection).
    SandboxOptions sandbox_options;
    // W16: external cancellation flags propagated into Scheduler and sandboxed
    // child processes (e.g. Agent::interrupt_requested, delegate job_stop).
    const std::atomic<bool>* external_cancel = nullptr;
    const std::atomic<bool>* external_cancel2 = nullptr;
    const std::atomic<bool>* external_cancel3 = nullptr;
    // W17 (Phase 1): per-node authorization gate. Consulted before every node
    // dispatch (the ToolGate today only sees top-level tool calls). Returning
    // a non-empty string vetoes that node with the reason; the node is
    // blocked and AuthorizationRefused is journaled. Empty means no gate.
    std::function<std::string(const NodeSpec&)> node_gate;
};

struct CoordinationResult {
    // True when the fabric handled the batch (including fail-closed refusals
    // and full-batch gate vetoes). False ONLY when the fabric declined (fabric
    // disabled or an unclassified tool needs the legacy path).
    bool handled = false;
    // True when the fabric failed closed (missing/expired/untrusted grant,
    // malformed arguments, or journal persistence failure). Zero tools ran.
    bool refused = false;
    // The reason the fabric declined (when !handled) or refused (when refused).
    std::string decline_reason;
    // One result per tool call, in call order. Only meaningful when handled.
    std::vector<std::string> results;
};

/// The internal tool name the agent submits execution graphs through
/// (Phase 1 §4.1). Intercepted by name in Agent::execute_tool_calls before
/// registry dispatch.
inline constexpr const char* kProposalToolName = "ariadne_submit_execution_graph";

/// The structured verdict a proposal run returns to the agent (Phase 1 §4.1
/// step 5): task id, final state, per-node verdicts, and where the durable
/// trace lives. Every field is runtime-side truth; nothing here is model
/// authored. `error` non-empty means the proposal was rejected or failed —
/// in which case nothing was executed (I3: no legacy fallback, ever).
struct ProposalOutcome {
    std::string task_id;      // runtime-assigned (make_task_id); empty when rejected pre-schedule
    std::string final_state;  // task-state name of the terminal state; empty when not scheduled
    std::string journal_dir;  // durable trace location; empty when unpersisted
    std::vector<std::pair<std::string, std::string>> node_verdicts;  // node id -> state name
    // W17 (Phase 3): the task-level verification outcomes (Phase 2), each
    // {criterion, evidence, verifier, ok}. Empty when the task never reached
    // verification. These are the evidence references the round-result payload
    // carries back to the agent.
    std::vector<core::Json> task_verification;
    std::string graph_digest;
    std::uint64_t terminal_seq = 0;
    std::vector<core::Json> node_results;
    std::vector<std::uint64_t> node_sequences;
    std::string error;        // rejection/failure reason; empty when the graph ran
    bool scheduled = false;   // the graph reached the Scheduler (regardless of verdicts)
};

// The execution coordinator. Adapt a batch of tool calls into a validated
// graph, run it through the Scheduler, and map the results back to the call
// order. When the fabric is disabled, a tool is unclassified, or the batch
// cannot be validated, the coordinator declines and the legacy path runs.
class ExecutionCoordinator {
public:
    explicit ExecutionCoordinator(tools::ToolRegistry* registry, CoordinatorOptions opt);

    // Adapt a batch of tool calls into a validated graph, run it through the
    // Scheduler, and map the results back to the call order. Returns
    // handled=false when the fabric declined.
    CoordinationResult run(const std::vector<core::ToolCall>& calls);

    // W17 (Phase 1): run a model-authored proposal graph end to end.
    // parse_proposal() -> trusted-field overwrite (task.id, workspace,
    // source_revision, grants — I2) -> accept_graph() -> Scheduler ->
    // structured verdict. Fail-closed (I3): any rejection returns an error
    // verdict with nothing executed; there is no legacy fallback.
    ProposalOutcome run_proposal(const core::Json& proposal);

private:
    // Build a graph from a batch of tool calls. Returns nullopt when any tool
    // is unclassified. The decline_reason is set when the graph cannot be built.
    std::optional<ExecutionGraph> build_graph(const std::vector<core::ToolCall>& calls,
                                                std::string& decline_reason);

    // Build the OperationExecutor the batch path and the proposal path share:
    // the same dispatch, sandbox isolation, error classification, and artifact
    // storage. `vg`, `journal_ptr`, and `store` must outlive the returned
    // executor (both call sites keep them alive for the Scheduler's lifetime).
    OperationExecutor make_run_executor(ValidatedGraph& vg, Journal* journal_ptr,
                                        ArtifactStore* store) const;
    // Open the durable journal for `task_id` under opt_.journal_dir (the same
    // <journal_dir>/<task id>/ layout the batch path uses). Returns nullptr
    // when journal_dir is unset or the open fails (err carries the reason).
    std::unique_ptr<Journal> open_journal(const std::string& task_id, std::string& err) const;

    tools::ToolRegistry* registry_;
    CoordinatorOptions opt_;
};

// ---- W17 (Phase 1): the proposal tool ----

// The ToolEntry for the proposal tool. The handler is a defensive stub: the
// agent intercepts the call by name before registry dispatch, so the stub
// never runs in production — it exists so the entry is well-formed and the
// registry listing is honest.
tools::ToolEntry proposal_tool_entry();

// Register the proposal tool iff the execution fabric is enabled (A1): the
// tool is absent from the registry when fabric is off, present when on. Both
// registration sites call this so the guard cannot drift.
void register_proposal_tool(tools::ToolRegistry& reg, bool fabric_enabled);

// ---- W16: shared runtime integration helpers ----
// Used identically by TUI (dd_tui.cpp), headless (dd_agent_main.cpp), and
// delegate children (delegate_tool.cpp).

// Pure filesystem lookup of the current git HEAD commit hash (handles normal
// repos, worktree .git files, and packed-refs; zero subprocesses).
std::string resolve_git_revision(const std::string& workspace);

// Parse "full" | "restricted" | "sandboxed" (case-insensitive); unknown values
// default to Full.
ExecutionProfile parse_execution_profile(const std::string& name);

// Parse operator-configured execution.fabric.grants YAML list into trusted
// CapabilityGrant entries (issuer="operator"). Expands "$workspace" or "."
// scopes to `workspace`. Skips malformed entries (missing capability or scope).
std::vector<CapabilityGrant> parse_fabric_grants(const core::Json* list,
                                                 const std::string& workspace);

// W16: narrow parent grants for a delegate child. Re-stamps issuer to
// "parent_task", drops capabilities not backed by `allowed_toolsets`, always
// drops ext.write, narrows wildcard ("*") write/process scopes to `workspace`
// when non-empty, and carries only the remaining unspent budget (dropping
// exhausted grants). A child can NEVER widen scope, budget, or effect.
std::vector<CapabilityGrant> narrow_child_grants(
    const std::vector<CapabilityGrant>& parent_grants,
    const std::vector<std::uint64_t>& parent_usage,
    const std::vector<std::string>& allowed_toolsets,
    const std::string& workspace);

}  // namespace execution
}  // namespace dd