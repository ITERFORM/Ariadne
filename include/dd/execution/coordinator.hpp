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

private:
    // Build a graph from a batch of tool calls. Returns nullopt when any tool
    // is unclassified. The decline_reason is set when the graph cannot be built.
    std::optional<ExecutionGraph> build_graph(const std::vector<core::ToolCall>& calls,
                                                std::string& decline_reason);

    tools::ToolRegistry* registry_;
    CoordinatorOptions opt_;
};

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